#include "mhdlc/infer/infer.hh"

#include <algorithm>
#include <cctype>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <utility>

#include "mhdlc/ib_parser.hh"
#include "mhdlc/infer/type_oracle.hh"
#include "mhdlc/infer/params.hh"
#include "slang/syntax/SyntaxPrinter.h"

namespace mhdlc::infer {
namespace {

using namespace slang::syntax;

/// Module-wide boolean control value: the last effective assignment wins.
/// Bare statements (`metahdl name;`) are no-ops, so they leave the previous
/// value (or @a defaultValue) in place, matching legacy behavior.
bool controlFlag(const ModuleIR& ir, std::string_view name, bool defaultValue) {
  return ir.boolControlAt(name, std::numeric_limits<size_t>::max(), defaultValue)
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
    if (!result) {
      result = &decl;
      continue;
    }
    // A module-level declaration is the one lowering emits; a pass-through
    // generate declaration only supplies inference data, so the module-level
    // one wins when a name is declared at both places.
    if (result->inGenerate && !decl.inGenerate) {
      result = &decl;
      continue;
    }
    if (result->inGenerate == decl.inGenerate &&
        !result->hasExplicitDirection && decl.hasExplicitDirection) {
      result = &decl;
      continue;
    }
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

/// Converts the bracket-inclusive declarator dimension text (`[N:0]`,
/// `[3:0][7:0]`) from DeclIR to the PortInfo convention: inner text without the
/// outer brackets, multiple dimensions joined by `][` (`N:0`, `3:0][7:0`), the
/// same representation PortInfo.widthExpr uses for packed dimensions. Lowering
/// wraps the whole run in one bracket pair.
std::string portArrayDimExpr(std::string_view unpackedDimsText) {
  if (unpackedDimsText.size() < 2 || unpackedDimsText.front() != '[' ||
      unpackedDimsText.back() != ']')
    return {};
  std::string inner(unpackedDimsText.substr(1, unpackedDimsText.size() - 2));
  return inner;
}

/// Bracket-inclusive source text of an unpacked dimension list
/// (`[N-1:0]`, `[3:0][7:0]`), matching DeclIR.unpackedDimsText. Trivia before
/// the first `[` is trimmed, while comments inside the dimension are preserved.
std::string dimensionListText(const SyntaxList<VariableDimensionSyntax>& dimensions) {
  std::string result;
  for (const VariableDimensionSyntax* dimension : dimensions) {
    if (!dimension)
      continue;
    slang::syntax::SyntaxPrinter printer;
    printer.setSquashNewlines(false);
    printer.print(*dimension);
    std::string text = printer.str();
    size_t begin = 0;
    while (begin < text.size() &&
           std::isspace(static_cast<unsigned char>(text[begin])))
      ++begin;
    size_t end = text.size();
    while (end > begin &&
           std::isspace(static_cast<unsigned char>(text[end - 1])))
      --end;
    result.append(text, begin, end - begin);
  }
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

//===----------------------------------------------------------------------===//
// Parameter override-value dependence
//===----------------------------------------------------------------------===//

const ExpressionSyntax* invocationArgumentExpression(
    const ArgumentSyntax& argument) {
  const PropertyExprSyntax* property = nullptr;
  if (argument.kind == SyntaxKind::OrderedArgument)
    property = argument.as<OrderedArgumentSyntax>().expr;
  else if (argument.kind == SyntaxKind::NamedArgument)
    property = argument.as<NamedArgumentSyntax>().expr;
  if (!property || property->kind != SyntaxKind::SimplePropertyExpr)
    return nullptr;
  const SequenceExprSyntax* sequence =
      property->as<SimplePropertyExprSyntax>().expr;
  if (!sequence || sequence->kind != SyntaxKind::SimpleSequenceExpr)
    return nullptr;
  return sequence->as<SimpleSequenceExprSyntax>().expr;
}

std::string_view invocationCalleeName(
    const InvocationExpressionSyntax& invocation) {
  if (!invocation.left)
    return {};
  switch (invocation.left->kind) {
    case SyntaxKind::IdentifierName:
      return invocation.left->as<IdentifierNameSyntax>().identifier.valueText();
    case SyntaxKind::SystemName:
      return invocation.left->as<SystemNameSyntax>().systemIdentifier.valueText();
    default:
      return {};
  }
}

/// True when @p param has a packed/typed declaration whose bit width is fixed
/// by its declaration, independent of the value an override assigns.
bool parameterHasFixedWidth(const ParamIR* param) {
  if (!param || !param->type)
    return false;
  const DataTypeSyntax& type = *param->type;
  if (type.kind == SyntaxKind::ImplicitType) {
    const auto& implicit = type.as<ImplicitTypeSyntax>();
    return implicit.signing || !implicit.dimensions.empty();
  }
  return true;
}

bool expressionValueDependsOnOverride(
    const ExpressionSyntax& expr,
    const std::map<std::string, const ParamIR*>& paramByName,
    const std::set<std::string>& dependent, int depth = 0);

bool expressionWidthDependsOnOverride(
    const ExpressionSyntax& expr,
    const std::map<std::string, const ParamIR*>& paramByName,
    const std::set<std::string>& dependent, int depth) {
  if (depth > 64)
    return true;
  const auto widthDepends = [&](const ExpressionSyntax* child) {
    return child && expressionWidthDependsOnOverride(
                        *child, paramByName, dependent, depth + 1);
  };
  const auto valueDepends = [&](const ExpressionSyntax* child) {
    return child && expressionValueDependsOnOverride(
                        *child, paramByName, dependent, depth + 1);
  };
  switch (expr.kind) {
    case SyntaxKind::IntegerLiteralExpression:
    case SyntaxKind::IntegerVectorExpression:
    case SyntaxKind::UnbasedUnsizedLiteralExpression:
    case SyntaxKind::RealLiteralExpression:
    case SyntaxKind::StringLiteralExpression:
    case SyntaxKind::TimeLiteralExpression:
    case SyntaxKind::NullLiteralExpression:
      return false;
    case SyntaxKind::IdentifierName: {
      const std::string name(
          expr.as<IdentifierNameSyntax>().identifier.valueText());
      if (!dependent.contains(name))
        return false;
      const auto it = paramByName.find(name);
      return !(it != paramByName.end() &&
               parameterHasFixedWidth(it->second));
    }
    case SyntaxKind::ParenthesizedExpression:
      return widthDepends(expr.as<ParenthesizedExpressionSyntax>().expression);
    case SyntaxKind::SignedCastExpression: {
      const auto& cast = expr.as<SignedCastExpressionSyntax>();
      return cast.inner && widthDepends(cast.inner->expression);
    }
    case SyntaxKind::ConcatenationExpression: {
      const auto& concat = expr.as<ConcatenationExpressionSyntax>();
      for (const auto* element : concat.expressions) {
        if (widthDepends(element))
          return true;
      }
      return false;
    }
    case SyntaxKind::MultipleConcatenationExpression: {
      const auto& concat = expr.as<MultipleConcatenationExpressionSyntax>();
      if (valueDepends(concat.expression) || !concat.concatenation)
        return true;
      for (const auto* element : concat.concatenation->expressions) {
        if (widthDepends(element))
          return true;
      }
      return false;
    }
    case SyntaxKind::ConditionalExpression: {
      const auto& conditional = expr.as<ConditionalExpressionSyntax>();
      return widthDepends(conditional.left) ||
             widthDepends(conditional.right);
    }
    case SyntaxKind::InvocationExpression: {
      const std::string_view name =
          invocationCalleeName(expr.as<InvocationExpressionSyntax>());
      if (name == "$bits" || name == "$size")
        return false; // result width is a fixed integer
      // Return types of user functions and other system calls are fixed by
      // their declaration; conservatively depend on nothing here.
      return false;
    }
    default:
      break;
  }
  if (BinaryExpressionSyntax::isKind(expr.kind)) {
    const auto& binary = expr.as<BinaryExpressionSyntax>();
    switch (expr.kind) {
      case SyntaxKind::EqualityExpression:
      case SyntaxKind::InequalityExpression:
      case SyntaxKind::LessThanExpression:
      case SyntaxKind::LessThanEqualExpression:
      case SyntaxKind::GreaterThanExpression:
      case SyntaxKind::GreaterThanEqualExpression:
      case SyntaxKind::LogicalAndExpression:
      case SyntaxKind::LogicalOrExpression:
        return false;
      default:
        return widthDepends(binary.left) || widthDepends(binary.right);
    }
  }
  switch (expr.kind) {
    case SyntaxKind::UnaryLogicalNotExpression:
    case SyntaxKind::UnaryBitwiseAndExpression:
    case SyntaxKind::UnaryBitwiseNandExpression:
    case SyntaxKind::UnaryBitwiseOrExpression:
    case SyntaxKind::UnaryBitwiseNorExpression:
    case SyntaxKind::UnaryBitwiseXorExpression:
    case SyntaxKind::UnaryBitwiseXnorExpression:
      return false;
    case SyntaxKind::UnaryPlusExpression:
    case SyntaxKind::UnaryMinusExpression:
    case SyntaxKind::UnaryBitwiseNotExpression:
      return widthDepends(
          expr.as<PrefixUnaryExpressionSyntax>().operand);
    default:
      return true;
  }
}

bool expressionValueDependsOnOverride(
    const ExpressionSyntax& expr,
    const std::map<std::string, const ParamIR*>& paramByName,
    const std::set<std::string>& dependent, int depth) {
  if (depth > 64)
    return true;
  const auto valueDepends = [&](const ExpressionSyntax* child) {
    return child && expressionValueDependsOnOverride(
                        *child, paramByName, dependent, depth + 1);
  };
  const auto widthDepends = [&](const ExpressionSyntax* child) {
    return child && expressionWidthDependsOnOverride(
                        *child, paramByName, dependent, depth + 1);
  };
  switch (expr.kind) {
    case SyntaxKind::IntegerLiteralExpression:
    case SyntaxKind::IntegerVectorExpression:
    case SyntaxKind::UnbasedUnsizedLiteralExpression:
    case SyntaxKind::RealLiteralExpression:
    case SyntaxKind::StringLiteralExpression:
    case SyntaxKind::TimeLiteralExpression:
    case SyntaxKind::NullLiteralExpression:
      return false;
    case SyntaxKind::IdentifierName: {
      const std::string name(
          expr.as<IdentifierNameSyntax>().identifier.valueText());
      return dependent.contains(name);
    }
    case SyntaxKind::ParenthesizedExpression:
      return valueDepends(expr.as<ParenthesizedExpressionSyntax>().expression);
    case SyntaxKind::SignedCastExpression: {
      const auto& cast = expr.as<SignedCastExpressionSyntax>();
      return cast.inner && valueDepends(cast.inner->expression);
    }
    case SyntaxKind::ConcatenationExpression: {
      const auto& concat = expr.as<ConcatenationExpressionSyntax>();
      for (const auto* element : concat.expressions) {
        if (valueDepends(element))
          return true;
      }
      return false;
    }
    case SyntaxKind::MultipleConcatenationExpression: {
      const auto& concat = expr.as<MultipleConcatenationExpressionSyntax>();
      if (valueDepends(concat.expression) || !concat.concatenation)
        return true;
      for (const auto* element : concat.concatenation->expressions) {
        if (valueDepends(element))
          return true;
      }
      return false;
    }
    case SyntaxKind::ConditionalExpression: {
      const auto& conditional = expr.as<ConditionalExpressionSyntax>();
      if (!conditional.predicate)
        return true;
      for (const auto* pattern : conditional.predicate->conditions) {
        if (!pattern || !pattern->expr || valueDepends(pattern->expr))
          return true;
      }
      return valueDepends(conditional.left) ||
             valueDepends(conditional.right);
    }
    case SyntaxKind::InvocationExpression: {
      const auto& invocation = expr.as<InvocationExpressionSyntax>();
      const std::string_view name = invocationCalleeName(invocation);
      if (name == "$bits" || name == "$size") {
        // Width queries depend on their argument's type, not its value.
        if (!invocation.arguments)
          return false;
        for (const auto* argument : invocation.arguments->parameters) {
          if (!argument)
            return true;
          const ExpressionSyntax* expression =
              invocationArgumentExpression(*argument);
          if (!expression || widthDepends(expression))
            return true;
        }
        return false;
      }
      if (!invocation.arguments)
        return false;
      for (const auto* argument : invocation.arguments->parameters) {
        if (!argument)
          return true;
        const ExpressionSyntax* expression =
            invocationArgumentExpression(*argument);
        if (!expression || valueDepends(expression))
          return true;
      }
      return false;
    }
    default:
      break;
  }
  if (BinaryExpressionSyntax::isKind(expr.kind)) {
    const auto& binary = expr.as<BinaryExpressionSyntax>();
    return valueDepends(binary.left) || valueDepends(binary.right);
  }
  switch (expr.kind) {
    case SyntaxKind::UnaryPlusExpression:
    case SyntaxKind::UnaryMinusExpression:
    case SyntaxKind::UnaryBitwiseNotExpression:
    case SyntaxKind::UnaryLogicalNotExpression:
    case SyntaxKind::UnaryBitwiseAndExpression:
    case SyntaxKind::UnaryBitwiseNandExpression:
    case SyntaxKind::UnaryBitwiseOrExpression:
    case SyntaxKind::UnaryBitwiseNorExpression:
    case SyntaxKind::UnaryBitwiseXorExpression:
    case SyntaxKind::UnaryBitwiseXnorExpression:
      return valueDepends(expr.as<PrefixUnaryExpressionSyntax>().operand);
    default:
      // Unknown/member/scoped selects are conservatively treated as
      // value-dependent when they may read a parameter.
      return true;
  }
}

/// Width lookup backed by the Phase A width table and the module's symbolic
/// parameter environment.
class SignalWidthLookup final : public Scope::WidthLookup {
public:
  using ConstantCallEvaluator =
      std::function<std::optional<int64_t>(const ExpressionSyntax&,
                                          const ParamEnv&)>;
  using OverrideDependenceCheck =
      std::function<bool(const ExpressionSyntax&)>;

  SignalWidthLookup(
      const std::map<std::string, WidthExpr>& widths, const ParamEnv& params,
      const ParamEnv& constantParams,
      const std::map<std::string, std::vector<WidthExpr>>& shapes,
      const mhdlc::ModuleDB& db, const PackageConstants& packages,
      const PackageTypes& packageTypes, const MetaHDLModuleSyntax& unit,
      const InterfaceAccessContext* interfaces,
      ConstantCallEvaluator constantCallEvaluator,
      OverrideDependenceCheck overrideDependenceCheck = {}) :
      widths_(widths),
      params_(params), constantParams_(constantParams), shapes_(shapes), db_(db),
      packages_(packages), packageTypes_(packageTypes),
      interfaces_(interfaces),
      constantCallEvaluator_(std::move(constantCallEvaluator)),
      overrideDependenceCheck_(std::move(overrideDependenceCheck)) {
    for (const auto* member : unit.members) {
      if (!member || member->kind != SyntaxKind::PackageImportDeclaration)
        continue;
      const auto& declaration = member->as<PackageImportDeclarationSyntax>();
      for (const auto* item : declaration.items) {
        if (!item)
          continue;
        const std::string package(item->package.valueText());
        if (package.empty())
          continue;
        if (item->item.kind == slang::parsing::TokenKind::Star) {
          wildcardImports_.insert(package);
          continue;
        }
        const std::string name(item->item.valueText());
        if (!name.empty())
          namedImports_[name].insert(package);
      }
    }
  }

  const WidthExpr* findSignalWidth(std::string_view name) const override {
    auto it = widths_.find(std::string(name));
    return it == widths_.end() ? nullptr : &it->second;
  }

  const WidthExpr* findParamValue(std::string_view name) const override {
    return params_.find(name);
  }

  const std::vector<WidthExpr>* findSignalShape(std::string_view name) const override {
    auto it = shapes_.find(std::string(name));
    return it == shapes_.end() ? nullptr : &it->second;
  }

  const mhdlc::IbTypeInfo* findType(std::string_view name,
                                    std::string_view package) const override {
    if (!package.empty()) {
      auto packageIt = packageTypes_.find(std::string(package));
      if (packageIt != packageTypes_.end()) {
        auto typeIt = packageIt->second.find(std::string(name));
        if (typeIt != packageIt->second.end())
          return &typeIt->second;
      }
      return db_.findType(name, package);
    }

    // Local typedefs are consulted by the caller before the width lookup.
    // Explicitly named imports take precedence over wildcard imports.
    const auto lookupImported =
        [&](const std::set<std::string>& importedPackages,
            bool& ambiguous) -> const mhdlc::IbTypeInfo* {
      const mhdlc::IbTypeInfo* found = nullptr;
      size_t count = 0;
      for (const auto& importedPackage : importedPackages) {
        const mhdlc::IbTypeInfo* match = nullptr;
        auto packageIt = packageTypes_.find(importedPackage);
        if (packageIt != packageTypes_.end()) {
          auto typeIt = packageIt->second.find(std::string(name));
          if (typeIt != packageIt->second.end())
            match = &typeIt->second;
        }
        // Imported packages compiled in separate SystemVerilog sources live
        // in the module database rather than the current unit's packageTypes_.
        if (!match)
          match = db_.findType(name, importedPackage);
        if (!match)
          continue;
        found = match;
        ++count;
      }
      ambiguous = count > 1;
      return count == 1 ? found : nullptr;
    };

    if (auto namedIt = namedImports_.find(std::string(name));
        namedIt != namedImports_.end()) {
      bool ambiguous = false;
      if (const mhdlc::IbTypeInfo* info =
              lookupImported(namedIt->second, ambiguous))
        return info;
      if (ambiguous)
        return nullptr;
    }
    bool ambiguous = false;
    if (const mhdlc::IbTypeInfo* info =
            lookupImported(wildcardImports_, ambiguous))
      return info;
    if (ambiguous)
      return nullptr;
    return db_.findType(name);
  }

  const WidthExpr* findScopedParamValue(std::string_view package,
                                        std::string_view name) const override {
    auto it = packages_.find(std::string(package));
    return it == packages_.end() ? nullptr : it->second.find(name);
  }

  const InterfaceReference* findInterfaceReference(
      std::string_view name) const override {
    return interfaces_ ? interfaces_->find(name) : nullptr;
  }

  const IbInterfaceInfo* findInterfaceDefinition(
      std::string_view type) const override {
    return db_.findInterface(type);
  }

  std::optional<int64_t> evaluateConstantCall(
      const ExpressionSyntax& expr) const override {
    if (!constantCallEvaluator_)
      return std::nullopt;
    const std::string key = printCompact(expr);
    if (const auto cached = constantCallCache_.find(key);
        cached != constantCallCache_.end())
      return cached->second;
    // Constant-call evaluation is intentionally unguarded here: generate
    // planning uses this lookup to fold module defaults for branch selection.
    // Width evaluation checks @c expressionDependsOnOverride before calling
    // this function (see evaluateConstantExpression in width.cpp).
    const std::optional<int64_t> value =
        constantCallEvaluator_(expr, constantParams_);
    constantCallCache_.emplace(key, value);
    return value;
  }

  bool expressionDependsOnOverride(
      const ExpressionSyntax& expr) const override {
    return overrideDependenceCheck_ && overrideDependenceCheck_(expr);
  }

private:
  const std::map<std::string, WidthExpr>& widths_;
  const ParamEnv& params_;
  const ParamEnv& constantParams_;
  const std::map<std::string, std::vector<WidthExpr>>& shapes_;
  const mhdlc::ModuleDB& db_;
  const PackageConstants& packages_;
  const PackageTypes& packageTypes_;
  std::set<std::string> wildcardImports_;
  std::map<std::string, std::set<std::string>> namedImports_;
  const InterfaceAccessContext* interfaces_ = nullptr;
  ConstantCallEvaluator constantCallEvaluator_;
  OverrideDependenceCheck overrideDependenceCheck_;
  /// Memoizes slang constant probes for this module; fixed-point width rounds
  /// revisit the same call sites repeatedly.
  mutable std::map<std::string, std::optional<int64_t>> constantCallCache_;
};

/// Width lookup for folding declared range text after the width fixed point:
/// only constant function calls resolve through the module's oracle. Parameter
/// names are left to the ordinary symbolic resolution so source spellings such
/// as `[W-1:0]` and package-scoped constants remain preserved.
class FunctionOnlyLookup final : public Scope::WidthLookup {
public:
  explicit FunctionOnlyLookup(const Scope::WidthLookup* evaluator) :
      evaluator_(evaluator) {}

  const WidthExpr* findSignalWidth(std::string_view) const override {
    return nullptr;
  }
  const WidthExpr* findParamValue(std::string_view) const override {
    return nullptr;
  }
  std::optional<int64_t> evaluateConstantCall(
      const ExpressionSyntax& expr) const override {
    return evaluator_ ? evaluator_->evaluateConstantCall(expr) : std::nullopt;
  }
  bool expressionDependsOnOverride(
      const ExpressionSyntax& expr) const override {
    return evaluator_ && evaluator_->expressionDependsOnOverride(expr);
  }

private:
  const Scope::WidthLookup* evaluator_;
};

/// Nearest scope that outlives the width fixed point.
///
/// Assignment callbacks run while a block scope created by the net-graph walker
/// is alive, but only the module scope and generate iteration scopes survive
/// until the fixed point. Constraints therefore retain that stable ancestor;
/// procedure block locals keep the historical module-scope RHS evaluation.
const Scope* stableScopeOf(const Scope& scope) {
  for (const Scope* current = &scope; current; current = current->parent()) {
    if (current->isGenerateScope())
      return current;
    if (current->isModuleScope() && !current->parent())
      return current;
  }
  return &scope;
}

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
    case SyntaxKind::IdentifierSelectName: {
      // The MetaHDL dialect parses `a[i][j]` as a single name with selectors.
      const std::string name(
          expr.as<IdentifierSelectNameSyntax>().identifier.valueText());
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
    case SyntaxKind::ScopedName: {
      // MetaHDL parses `a.b` (and `a.b[i]`) as a ScopedName with the Dot
      // separator; the lvalue root is the leftmost name.
      auto& scoped = expr.as<ScopedNameSyntax>();
      if (scoped.separator.kind == slang::parsing::TokenKind::Dot)
        collectLValueNames(*scoped.left, scope, names);
      return;
    }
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

} // namespace

namespace {

/// Width lookup that resolves parameter names from an explicit constant
/// environment first, then delegates every other query to the enclosing scope
/// lookup.
class ConstantParamLookup final : public Scope::WidthLookup {
public:
  ConstantParamLookup(const ParamEnv& params, const Scope::WidthLookup* fallback) :
      params_(params), fallback_(fallback) {}

  const WidthExpr* findSignalWidth(std::string_view name) const override {
    return fallback_ ? fallback_->findSignalWidth(name) : nullptr;
  }
  const WidthExpr* findParamValue(std::string_view name) const override {
    if (const WidthExpr* value = params_.find(name); value && !value->isUnknown())
      return value;
    return fallback_ ? fallback_->findParamValue(name) : nullptr;
  }
  const std::vector<WidthExpr>* findSignalShape(std::string_view name) const override {
    return fallback_ ? fallback_->findSignalShape(name) : nullptr;
  }
  const IbTypeInfo* findType(std::string_view name,
                             std::string_view package) const override {
    return fallback_ ? fallback_->findType(name, package) : nullptr;
  }
  const WidthExpr* findScopedParamValue(std::string_view package,
                                        std::string_view name) const override {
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
  std::optional<int64_t> evaluateConstantCall(
      const ExpressionSyntax& expr) const override {
    return fallback_ ? fallback_->evaluateConstantCall(expr) : std::nullopt;
  }
  bool expressionDependsOnOverride(
      const ExpressionSyntax& expr) const override {
    return fallback_ && fallback_->expressionDependsOnOverride(expr);
  }

private:
  const ParamEnv& params_;
  const Scope::WidthLookup* fallback_ = nullptr;
};

} // namespace

std::optional<int64_t> evaluateInterfaceIndexConstant(
    const ExpressionSyntax& expr, const Scope& scope, const ParamEnv& params) {
  ConstantParamLookup lookup(params, scope.widthLookup());
  Scope evaluator(&scope);
  evaluator.setWidthLookup(&lookup);
  const WidthExpr value = evalConstant(expr, evaluator);
  if (!value.isConstant())
    return std::nullopt;
  return value.value;
}

WidthExpr joinWidth(const WidthExpr& current, const WidthExpr& candidate,
                    const ParamEnv* values, const GenvarEnvs* genvarEnvs,
                    bool* selectedByValue) {
  const WidthExpr left =
      values ? reduceMaxWithParams(current, *values, genvarEnvs, selectedByValue)
             : current;
  const WidthExpr right =
      values ? reduceMaxWithParams(candidate, *values, genvarEnvs, selectedByValue)
             : candidate;
  if (left == right)
    return left;
  if (values) {
    // Candidates that fold to a numeric value are ranked by that value
    // (legacy behavior): the wider one wins and equal sizes keep the spelling
    // that references a parameter. Once an override-dependent candidate takes
    // part, the result depends on the parameter values in effect.
    const std::optional<int64_t> leftValue =
        values->substitute(left).constantValue();
    const std::optional<int64_t> rightValue =
        values->substitute(right).constantValue();
    if (leftValue && rightValue) {
      if (selectedByValue != nullptr && (values->dependsOnOverride(left) ||
                                        values->dependsOnOverride(right)))
        *selectedByValue = true;
      if (*leftValue == *rightValue)
        return selectEqualWidth(left, right, *values);
      return *leftValue > *rightValue ? left : right;
    }
  }
  if (left.isUnknown())
    return right;
  if (right.isUnknown())
    return left;
  if (left.isConstant() && right.isConstant())
    return WidthExpr::constant(std::max(left.value, right.value));
  // Symbolic widths are treated as wider than concrete ones: keep the symbolic
  // expression so parameterization is preserved.
  if (left.isConstant())
    return right;
  if (right.isConstant())
    return left;
  // Canonical max of two candidates without numeric values. It has no range
  // spelling and is reported as an unresolved width.
  return WidthExpr::max(left, right);
}

namespace {

//===----------------------------------------------------------------------===//
// Multi-dimensional packed (MDA) shape inference
//===----------------------------------------------------------------------===//

/// True when @a value mentions a name that is not a module parameter. A select
/// index must normalize to constants/parameter bounds; an implicit-net symbol
/// (the evaluator's fallback for an undeclared name) is not a dimension bound.
bool hasNonParameterSymbol(const WidthExpr& value, const Scope& scope) {
  if (value.kind == WidthExpr::Kind::Symbol)
    return scope.resolve(value.name) != NameClass::Param;
  for (const auto& arg : value.args) {
    if (hasNonParameterSymbol(arg, scope))
      return true;
  }
  return false;
}

std::optional<WidthExpr> computeSelectorDimensionBound(
    const SelectorSyntax& selector, const Scope& scope) {
  auto plusOne = [](WidthExpr value) {
    return WidthExpr::add(std::move(value), WidthExpr::constant(1));
  };
  switch (selector.kind) {
    case SyntaxKind::BitSelect: {
      WidthExpr index = evalConstant(*selector.as<BitSelectSyntax>().expr, scope);
      if (index.isUnknown() || index.containsUnknown())
        return std::nullopt;
      return plusOne(std::move(index));
    }
    case SyntaxKind::SimpleRangeSelect: {
      auto& range = selector.as<RangeSelectSyntax>();
      if (!range.left || !range.right)
        return std::nullopt;
      WidthExpr left = evalConstant(*range.left, scope);
      WidthExpr right = evalConstant(*range.right, scope);
      if (left.isUnknown() || right.isUnknown())
        return std::nullopt;
      if (left.isConstant() && right.isConstant())
        return WidthExpr::constant(std::max(left.value, right.value) + 1);
      // One zero bound makes the other bound the maximum.
      if (left.isConstant() && left.value == 0)
        return plusOne(std::move(right));
      if (right.isConstant() && right.value == 0)
        return plusOne(std::move(left));
      if (left == right)
        return plusOne(std::move(left));
      // A nonzero lower bound still proves the base contains the higher
      // index. Keep both bounds so a folded parameter can pick the wider one.
      return plusOne(WidthExpr::max(std::move(left), std::move(right)));
    }
    case SyntaxKind::AscendingRangeSelect: {
      // [start +: width] covers start .. start+width-1.
      auto& range = selector.as<RangeSelectSyntax>();
      if (!range.left || !range.right)
        return std::nullopt;
      WidthExpr start = evalConstant(*range.left, scope);
      WidthExpr width = evalConstant(*range.right, scope);
      if (start.isUnknown() || width.isUnknown())
        return std::nullopt;
      return WidthExpr::add(std::move(start), std::move(width));
    }
    case SyntaxKind::DescendingRangeSelect: {
      // [start -: width] covers start-width+1 .. start.
      auto& range = selector.as<RangeSelectSyntax>();
      if (!range.left)
        return std::nullopt;
      WidthExpr start = evalConstant(*range.left, scope);
      if (start.isUnknown())
        return std::nullopt;
      return plusOne(std::move(start));
    }
    default:
      return std::nullopt;
  }
}

/// True for the part-select selector kinds: `[l:r]`, `[s +: w]`, `[s -: w]`.
bool isPartSelect(const SelectorSyntax& selector) {
  switch (selector.kind) {
    case SyntaxKind::SimpleRangeSelect:
    case SyntaxKind::AscendingRangeSelect:
    case SyntaxKind::DescendingRangeSelect:
      return true;
    default:
      return false;
  }
}

/// Width one packed dimension needs to contain one select's index range.
///
/// A bit select at index @c i needs `i + 1` elements; a part-select
/// `[l:r]` needs `max(l, r) + 1`; an indexed part-select `[s +: w]` needs
/// `s + w` and `[s -: w]` needs `s + 1`. Parameters stay symbolic so
/// `[W-1:0]` yields `W`.
std::optional<WidthExpr> selectorDimensionBound(const SelectorSyntax& selector,
                                                const Scope& scope) {
  std::optional<WidthExpr> bound = computeSelectorDimensionBound(selector, scope);
  if (!bound || bound->isUnknown() || hasNonParameterSymbol(*bound, scope))
    return std::nullopt;
  return bound;
}

/// One packed dimension of an undeclared select base's current shape.
///
/// A lower-bound fact says the dimension is at least @c width wide (a select at
/// index @c i needs `i + 1`). An exact fact says the selected value's remaining
/// type must match the opposite side of an assignment dimension by dimension.
struct DimensionFact {
  WidthExpr width;
  bool exact = false;
  slang::SourceLocation location;
};

/// The packed shape one use requires from its select base.
struct ShapeRequirement {
  std::vector<DimensionFact> dims;
  /// True when the use also fixes the number of dimensions: the selected
  /// value's remaining type must equal the opposite side's shape exactly.
  bool exactLength = false;
  /// A dimension bound of this use was selected among several candidates by
  /// their numeric values, with an override-dependent candidate taking part.
  bool valueSelected = false;
  slang::SourceLocation location;
};

/// Current inferred packed shape of one undeclared select base.
///
/// Evidence is merged as soon as a use is seen. A use may widen a dimension or
/// append trailing dimensions, but never shrink or overwrite a shape an
/// earlier use inferred; an irreconcilable use is an error at its location.
struct InferredShapeState {
  std::vector<DimensionFact> dims;
  bool exactLength = false;
  /// A dimension bound of this use was selected among several candidates by
  /// their numeric values, with an override-dependent candidate taking part.
  bool valueSelected = false;
  /// Set after a fatal diagnostic: later uses are not merged and the base is
  /// not emitted.
  bool failed = false;
};

std::string shapeText(const std::vector<WidthExpr>& dims) {
  std::string text;
  for (const WidthExpr& dim : dims) {
    if (!text.empty())
      text += "][";
    const std::string range = widthRangeText(dim);
    text += range.empty() ? "0:0" : range;
  }
  return text.empty() ? "<scalar>" : "[" + text + "]";
}

bool failShape(InferredShapeState& state, std::string_view name, std::string detail,
               slang::SourceLocation location, std::vector<Diagnostic>& diagnostics) {
  diagnostics.push_back(Diagnostic::error(
      "mhdl::infer.mda-shape-mismatch",
      "cannot extend the inferred shape of '" + std::string(name) + "': " + detail,
      location));
  state.failed = true;
  return false;
}

std::optional<int64_t> shapeWidthValue(const WidthExpr& width,
                                       const ParamEnv* values) {
  if (values)
    return values->substitute(width).constantValue();
  return width.isConstant() ? std::optional<int64_t>(width.value) : std::nullopt;
}

/// Merges one use's required shape into the current inferred shape.
///
/// Returns false when the use conflicts with the current shape. The merge is
/// monotonic: sizes join to the larger value (a dimension only grows), and an
/// exact dimension keeps its exactness only when every candidate folds to a
/// numeric value and none of them depends on a parameter override. Such
/// override-dependent or symbolic joins become lower bounds (`exact = false`).
/// Widths are compared by their folded parameter values when @a values is
/// available; equal sizes keep the parameterized spelling.
bool mergeShapeRequirement(InferredShapeState& state, const ShapeRequirement& required,
                           std::string_view name, const ParamEnv* values,
                           std::vector<Diagnostic>& diagnostics) {
  if (state.failed)
    return false;
  if (required.valueSelected)
    state.valueSelected = true;
  std::vector<DimensionFact> incomingDims = required.dims;
  if (values) {
    for (auto& dim : incomingDims)
      dim.width =
          reduceMaxWithParams(dim.width, *values, nullptr, &state.valueSelected);
  }
  const size_t common = std::min(state.dims.size(), incomingDims.size());
  for (size_t dimension = 0; dimension < common; ++dimension) {
    DimensionFact& current = state.dims[dimension];
    const DimensionFact& incoming = incomingDims[dimension];
    if (values)
      current.width = reduceMaxWithParams(current.width, *values, nullptr,
                                          &state.valueSelected);
    if (current.width == incoming.width) {
      current.exact = current.exact || incoming.exact;
      continue;
    }
    const std::optional<int64_t> currentValue =
        shapeWidthValue(current.width, values);
    const std::optional<int64_t> incomingValue =
        shapeWidthValue(incoming.width, values);
    if (currentValue && incomingValue) {
      if (values && (values->dependsOnOverride(current.width) ||
                     values->dependsOnOverride(incoming.width)))
        state.valueSelected = true;
      if (*currentValue == *incomingValue) {
        // Same size, different spelling: keep the parameterized operand so
        // auto-parameterization survives.
        if (values && referencesParam(incoming.width, *values))
          current.width = incoming.width;
        current.exact = current.exact || incoming.exact;
        continue;
      }
      if (values && (values->dependsOnOverride(current.width) ||
                     values->dependsOnOverride(incoming.width))) {
        // An override-dependent candidate is ranked by the values in effect:
        // the wider one wins, and the join is a lower bound rather than an
        // exact dimension because an override could flip the choice.
        if (*incomingValue > *currentValue)
          current.width = incoming.width;
        current.exact = false;
        continue;
      }
      const std::string dimensionText = "dimension " + std::to_string(dimension);
      if (current.exact && incoming.exact) {
        return failShape(state, name,
                         dimensionText + " is already exactly " +
                             current.width.toString() + " but this use requires " +
                             incoming.width.toString(),
                         required.location, diagnostics);
      }
      if (current.exact) {
        // A lower-bound use is satisfied by a wider exact dimension.
        if (*incomingValue > *currentValue) {
          return failShape(state, name,
                           dimensionText + " is already exactly " +
                               current.width.toString() + " but this use needs at least " +
                               incoming.width.toString(),
                           required.location, diagnostics);
        }
        continue;
      }
      if (incoming.exact) {
        // Never shrink: an exact requirement below the current lower bound
        // cannot be reconciled by extension.
        if (*incomingValue < *currentValue) {
          return failShape(state, name,
                           "this use would shrink " + dimensionText + " to " +
                               incoming.width.toString() + ", but it is already inferred as at least " +
                               current.width.toString(),
                           required.location, diagnostics);
        }
        current = DimensionFact{incoming.width, true, incoming.location};
        continue;
      }
      if (*incomingValue > *currentValue)
        current.width = incoming.width;
      continue;
    }

    // A candidate without a numeric value cannot be ranked: keep the symbolic
    // max. Such a width has no range spelling: for a net width it is reported
    // after inference as `mhdl::infer.unresolved-width`; for a select
    // dimension the shape build fails earlier and reports
    // `mhdl::infer.mda-shape-unresolved`.
    current.width = WidthExpr::max(current.width, incoming.width);
    current.exact = false;
    continue;
  }
  if (incomingDims.size() > state.dims.size()) {
    if (state.exactLength) {
      return failShape(state, name,
                       "its inferred shape has exactly " +
                           std::to_string(state.dims.size()) +
                           " dimension(s) but this use selects " +
                           std::to_string(incomingDims.size()),
                       required.location, diagnostics);
    }
    for (size_t dimension = state.dims.size(); dimension < incomingDims.size();
         ++dimension)
      state.dims.push_back(incomingDims[dimension]);
  }
  else if (required.exactLength && incomingDims.size() < state.dims.size()) {
    return failShape(state, name,
                     "this use fixes " + std::to_string(incomingDims.size()) +
                         " dimension(s) but the shape already has " +
                         std::to_string(state.dims.size()),
                     required.location, diagnostics);
  }
  if (required.exactLength)
    state.exactLength = true;
  return true;
}

void reportUnresolvedShape(std::string_view name, size_t dimension,
                           slang::SourceLocation location,
                           std::vector<Diagnostic>& diagnostics) {
  diagnostics.push_back(Diagnostic::error(
      "mhdl::infer.mda-shape-unresolved",
      "cannot infer dimension " + std::to_string(dimension) + " of undeclared '" +
          std::string(name) +
          "' from this select; every index and range bound must be constant or "
          "parameter-bound, or the net must be declared explicitly",
      location));
}

/// Converts a select chain into one lower-bound fact per selected dimension.
/// Returns false (and the offending dimension/location) when a bound cannot be
/// normalized to a constant or module parameter.
bool requirementFromSelects(const std::vector<const ElementSelectSyntax*>& selects,
                            const Scope& scope, const ParamEnv* values,
                            ShapeRequirement& required,
                            size_t& unresolvedDimension,
                            slang::SourceLocation& unresolvedLocation) {
  const std::vector<ParamEnv>* genvarEnvs = nullptr;
  if (values && scope.widthLookup())
    genvarEnvs = scope.widthLookup()->findGenvarEnvironments();
  for (size_t dimension = 0; dimension < selects.size(); ++dimension) {
    const ElementSelectSyntax* select = selects[dimension];
    unresolvedDimension = dimension;
    unresolvedLocation = select->getFirstToken().location();
    std::optional<WidthExpr> bound =
        select->selector ? selectorDimensionBound(*select->selector, scope) : std::nullopt;
    if (!bound)
      return false;
    WidthExpr width = std::move(*bound);
    if (values)
      width = reduceMaxWithParams(width, *values, genvarEnvs,
                                  &required.valueSelected);
    required.dims.push_back(
        DimensionFact{std::move(width), /* exact */ false, unresolvedLocation});
  }
  return true;
}

/// Select chain of an expression in source order.
///
/// MetaHDL parses `a[i][j]` as an IdentifierSelectName with a selector list;
/// plain SystemVerilog produces nested ElementSelectExpressions. Both forms are
/// flattened here.
std::vector<const ElementSelectSyntax*> selectChainOf(const ExpressionSyntax& expr) {
  std::vector<const ElementSelectSyntax*> selects;
  if (expr.kind == SyntaxKind::IdentifierSelectName) {
    for (const ElementSelectSyntax* select :
         expr.as<IdentifierSelectNameSyntax>().selectors) {
      if (select)
        selects.push_back(select);
    }
    return selects;
  }
  const ExpressionSyntax* base = &expr;
  while (base->kind == SyntaxKind::ElementSelectExpression) {
    auto& select = base->as<ElementSelectExpressionSyntax>();
    selects.push_back(select.select.get());
    base = select.left;
  }
  std::reverse(selects.begin(), selects.end());
  return selects;
}

/// Identifier at the root of a select chain, or nullopt for any other base.
std::optional<std::string> selectChainBase(const ExpressionSyntax& expr) {
  if (expr.kind == SyntaxKind::IdentifierSelectName) {
    return std::string(
        expr.as<IdentifierSelectNameSyntax>().identifier.valueText());
  }
  const ExpressionSyntax* base = &expr;
  while (base->kind == SyntaxKind::ElementSelectExpression)
    base = base->as<ElementSelectExpressionSyntax>().left;
  if (base->kind != SyntaxKind::IdentifierName)
    return std::nullopt;
  return std::string(base->as<IdentifierNameSyntax>().identifier.valueText());
}

/// Packed dimensions of the data types that spell them on the type itself.
/// Named types keep them inside the type name instead.
const SyntaxList<VariableDimensionSyntax>* packedDimensionsOfType(
    const DataTypeSyntax& type) {
  if (IntegerTypeSyntax::isKind(type.kind))
    return &type.as<IntegerTypeSyntax>().dimensions;
  switch (type.kind) {
    case SyntaxKind::ImplicitType:
      return &type.as<ImplicitTypeSyntax>().dimensions;
    case SyntaxKind::StructType:
    case SyntaxKind::UnionType:
      return &type.as<StructUnionTypeSyntax>().dimensions;
    case SyntaxKind::EnumType:
      return &type.as<EnumTypeSyntax>().dimensions;
    default:
      return nullptr;
  }
}

/// Lower bound (LSB index) of a range selector when both bounds fold to
/// constants. Non-zero-based ranges keep their own indices; a symbolic range
/// returns nullopt so the width-only fallback never reports a false
/// out-of-bounds select.
std::optional<int64_t> constantSelectorLow(const SelectorSyntax& selector,
                                           const Scope& scope) {
  switch (selector.kind) {
    case SyntaxKind::SimpleRangeSelect: {
      const auto& range = selector.as<RangeSelectSyntax>();
      if (!range.left || !range.right)
        return std::nullopt;
      const WidthExpr left = evalConstant(*range.left, scope);
      const WidthExpr right = evalConstant(*range.right, scope);
      if (left.isConstant() && right.isConstant())
        return std::min(left.value, right.value);
      // A symbolic MSB with a zero LSB is the usual [W-1:0] form; a symbolic
      // LSB with a zero MSB is [0:W-1]. Other symbolic orientations stay
      // unchecked instead of guessing.
      if (right.isConstant() && right.value == 0)
        return right.value;
      if (left.isConstant() && left.value == 0)
        return left.value;
      return std::nullopt;
    }
    case SyntaxKind::AscendingRangeSelect: {
      const auto& range = selector.as<RangeSelectSyntax>();
      if (!range.left)
        return std::nullopt;
      const WidthExpr left = evalConstant(*range.left, scope);
      return left.isConstant() ? std::optional<int64_t>(left.value) : std::nullopt;
    }
    case SyntaxKind::DescendingRangeSelect: {
      const auto& range = selector.as<RangeSelectSyntax>();
      if (!range.left || !range.right)
        return std::nullopt;
      const WidthExpr start = evalConstant(*range.left, scope);
      const WidthExpr width = evalConstant(*range.right, scope);
      if (!start.isConstant() || !width.isConstant())
        return std::nullopt;
      return start.value - width.value + 1;
    }
    default:
      return std::nullopt;
  }
}

/// Lower bound of a declaration's packed dimension; see constantSelectorLow.
std::optional<int64_t> constantDimensionLow(const VariableDimensionSyntax& dimension,
                                            const Scope& scope) {
  if (!dimension.specifier ||
      dimension.specifier->kind != SyntaxKind::RangeDimensionSpecifier)
    return std::nullopt;
  const SelectorSyntax* selector =
      dimension.specifier->as<RangeDimensionSpecifierSyntax>().selector;
  if (!selector)
    return std::nullopt;
  return constantSelectorLow(*selector, scope);
}

const SelectorSyntax* dimensionSelector(const VariableDimensionSyntax& dimension) {
  if (!dimension.specifier ||
      dimension.specifier->kind != SyntaxKind::RangeDimensionSpecifier)
    return nullptr;
  return dimension.specifier->as<RangeDimensionSpecifierSyntax>().selector;
}

/// Numeric [low, high] index span of a range selector with parameter defaults
/// folded. Ascending ranges span their own indices; both endpoints must fold.
std::optional<std::pair<int64_t, int64_t>> concreteSelectorSpan(
    const SelectorSyntax& selector, const Scope& scope, const ParamEnv* values) {
  auto fold = [&](const ExpressionSyntax& expr) -> std::optional<int64_t> {
    WidthExpr value = evalConstant(expr, scope);
    if (values)
      value = values->substitute(value);
    return value.constantValue();
  };
  switch (selector.kind) {
    case SyntaxKind::SimpleRangeSelect: {
      const auto& range = selector.as<RangeSelectSyntax>();
      if (!range.left || !range.right)
        return std::nullopt;
      const auto left = fold(*range.left);
      const auto right = fold(*range.right);
      if (!left || !right)
        return std::nullopt;
      return std::make_pair(std::min(*left, *right), std::max(*left, *right));
    }
    case SyntaxKind::AscendingRangeSelect: {
      const auto& range = selector.as<RangeSelectSyntax>();
      if (!range.left || !range.right)
        return std::nullopt;
      const auto start = fold(*range.left);
      const auto width = fold(*range.right);
      if (!start || !width || *width <= 0)
        return std::nullopt;
      return std::make_pair(*start, *start + *width - 1);
    }
    case SyntaxKind::DescendingRangeSelect: {
      const auto& range = selector.as<RangeSelectSyntax>();
      if (!range.left || !range.right)
        return std::nullopt;
      const auto start = fold(*range.left);
      const auto width = fold(*range.right);
      if (!start || !width || *width <= 0)
        return std::nullopt;
      return std::make_pair(*start - *width + 1, *start);
    }
    default:
      return std::nullopt;
  }
}

struct DeclaredDimension {
  WidthExpr width;
  /// Concrete LSB index; unset for a symbolic range. The trailing 1-bit
  /// element of a packed vector is a selectable level at index 0.
  std::optional<int64_t> low;
};

/// One packed level of a declared dimension. A fully folded numeric span wins
/// over the symbolic width so ascending and descending ranges agree on both
/// the width and the index range.
std::optional<DeclaredDimension> declaredDimensionShape(
    const VariableDimensionSyntax& dimension, const Scope& scope,
    const ParamEnv* values) {
  if (const SelectorSyntax* selector = dimensionSelector(dimension)) {
    if (auto span = concreteSelectorSpan(*selector, scope, values))
      return DeclaredDimension{
          WidthExpr::constant(span->second - span->first + 1), span->first};
  }
  WidthExpr width = dimensionWidth(dimension, scope, nullptr);
  if (width.isUnknown())
    return std::nullopt;
  return DeclaredDimension{std::move(width), constantDimensionLow(dimension, scope)};
}

/// Packed levels of an explicitly declared multi-dimensional packed value:
/// every declared dimension plus the innermost element width. Returns nullopt
/// for single-dimension/typed declarations, which keep the legacy behavior
/// and are never bounds-checked here.
std::optional<std::vector<DeclaredDimension>> declaredDimensionsOf(
    std::string_view name, const Scope& scope) {
  const NameClass kind = scope.resolve(name);
  if (kind != NameClass::ModuleSignal && kind != NameClass::Local)
    return std::nullopt;
  const DataTypeSyntax* type = kind == NameClass::Local ? scope.localType(name)
                                                        : scope.signalType(name);
  if (!type)
    return std::nullopt;
  const SyntaxList<VariableDimensionSyntax>* dimensions = packedDimensionsOfType(*type);
  if (!dimensions)
    return std::nullopt;
  const std::optional<std::vector<WidthExpr>> shape =
      packedTypeShape(*type, scope, nullptr);
  if (!shape || shape->size() <= 2)
    return std::nullopt;

  std::vector<DeclaredDimension> result;
  size_t index = 0;
  for (const VariableDimensionSyntax* dimension : *dimensions) {
    result.push_back(DeclaredDimension{
        shape->at(index),
        dimension ? constantDimensionLow(*dimension, scope) : std::nullopt});
    ++index;
  }
  // The packed element width is the last shape entry and is selectable with
  // implicit `[width-1:0]` indices.
  result.push_back(DeclaredDimension{shape->back(), int64_t{0}});
  return result;
}

/// True when a declaration spells out a width that select uses must respect.
///
/// A bare `logic w;` / `input w;` keeps the legacy "one bit until a use
/// widens it" behavior; every ranged, typed or compiler-generated declaration
/// is width-locked.
bool declaresExplicitWidth(const DeclIR& decl) {
  if (decl.compilerGenerated)
    return true;
  if (decl.isInterface)
    return false;
  if (decl.packedDimensions && !decl.packedDimensions->empty())
    return true;
  if (!decl.type)
    return false;
  if (IntegerTypeSyntax::isKind(decl.type->kind)) {
    const auto& integer = decl.type->as<IntegerTypeSyntax>();
    if (!integer.dimensions.empty())
      return true;
    const std::string_view keyword = integer.keyword.valueText();
    return keyword != "logic" && keyword != "reg" && keyword != "bit";
  }
  if (decl.type->kind == SyntaxKind::ImplicitType)
    return !decl.type->as<ImplicitTypeSyntax>().dimensions.empty();
  return true;
}

/// Declared packed levels of one declaration, used to bound-check select
/// chains. Unlike declaredDimensionsOf this includes one-dimensional
/// declarations and ranges carried directly by a nonport declaration.
std::optional<std::vector<DeclaredDimension>> declaredSelectShapesOf(
    const DeclIR& decl, const Scope& scope,
    const std::map<std::string, WidthExpr>& widths, const ParamEnv* values) {
  if (decl.isInterface || !decl.unpackedDimsText.empty())
    return std::nullopt;
  std::vector<DeclaredDimension> result;
  if (decl.packedDimensions && !decl.packedDimensions->empty()) {
    for (const VariableDimensionSyntax* dimension : *decl.packedDimensions) {
      if (!dimension)
        return std::nullopt;
      std::optional<DeclaredDimension> level =
          declaredDimensionShape(*dimension, scope, values);
      if (!level)
        return std::nullopt;
      result.push_back(std::move(*level));
    }
    result.push_back(DeclaredDimension{WidthExpr::constant(1), int64_t{0}});
    return result;
  }
  if (!decl.type)
    return std::nullopt;
  if (decl.type->kind == SyntaxKind::NamedType) {
    const SyntaxList<ElementSelectSyntax>* selectors =
        namedTypePackedSelectors(*decl.type);
    if (selectors && !selectors->empty()) {
      const std::optional<std::vector<WidthExpr>> shape =
          packedTypeShape(*decl.type, scope, nullptr);
      if (!shape || shape->size() != selectors->size() + 1)
        return std::nullopt;
      size_t index = 0;
      for (const ElementSelectSyntax* select : *selectors) {
        if (select && select->selector) {
          if (auto span = concreteSelectorSpan(*select->selector, scope, values)) {
            result.push_back(DeclaredDimension{
                WidthExpr::constant(span->second - span->first + 1), span->first});
            ++index;
            continue;
          }
        }
        result.push_back(DeclaredDimension{
            shape->at(index++),
            select && select->selector
                ? constantSelectorLow(*select->selector, scope)
                : std::nullopt});
      }
      result.push_back(DeclaredDimension{shape->back(), int64_t{0}});
      return result;
    }
  }
  const SyntaxList<VariableDimensionSyntax>* dimensions =
      packedDimensionsOfType(*decl.type);
  if (dimensions && !dimensions->empty()) {
    const std::optional<std::vector<WidthExpr>> shape =
        packedTypeShape(*decl.type, scope, nullptr);
    if (!shape || shape->size() != dimensions->size() + 1)
      return std::nullopt;
    size_t index = 0;
    for (const VariableDimensionSyntax* dimension : *dimensions) {
      const SelectorSyntax* selector =
          dimension ? dimensionSelector(*dimension) : nullptr;
      if (selector) {
        if (auto span = concreteSelectorSpan(*selector, scope, values)) {
          result.push_back(DeclaredDimension{
              WidthExpr::constant(span->second - span->first + 1), span->first});
          ++index;
          continue;
        }
      }
      result.push_back(DeclaredDimension{
          shape->at(index++),
          dimension ? constantDimensionLow(*dimension, scope) : std::nullopt});
    }
    result.push_back(DeclaredDimension{shape->back(), int64_t{0}});
    return result;
  }
  // A scalar or keyword/typedef width without explicit packed dimensions has
  // one selectable `[width-1:0]` level.
  auto width = widths.find(decl.name);
  if (width == widths.end() || width->second.isUnknown())
    return std::nullopt;
  return std::vector<DeclaredDimension>{
      DeclaredDimension{width->second, int64_t{0}}};
}

/// Reports a select beyond an explicit declaration's dimension. Only
/// multi-dimensional packed declarations are checked, so single-dimension
/// behavior stays exactly as before.
void checkDeclaredSelectBounds(std::string_view name,
                               const std::vector<const ElementSelectSyntax*>& selects,
                               const Scope& scope,
                               std::vector<Diagnostic>& diagnostics) {
  const std::optional<std::vector<DeclaredDimension>> dimensions =
      declaredDimensionsOf(name, scope);
  if (!dimensions)
    return;
  for (size_t level = 0; level < selects.size(); ++level) {
    const ElementSelectSyntax* select = selects[level];
    if (!select->selector)
      continue;
    const slang::SourceLocation location = select->getFirstToken().location();
    if (level >= dimensions->size()) {
      diagnostics.push_back(Diagnostic::error(
          "mhdl::infer.mda-select-out-of-bounds",
          "'" + std::string(name) + "' selects level " + std::to_string(level) +
              " but its declared packed shape has only " +
              std::to_string(dimensions->size()) + " level(s)",
          location));
      return;
    }
    const DeclaredDimension& dimension = (*dimensions)[level];
    if (!dimension.low || !dimension.width.isConstant())
      continue;
    const int64_t low = *dimension.low;
    const int64_t high = low + dimension.width.value - 1;
    auto checkBound = [&](const WidthExpr& value, std::string_view what) {
      if (!value.isConstant() || (value.value >= low && value.value <= high))
        return;
      diagnostics.push_back(Diagnostic::error(
          "mhdl::infer.mda-select-out-of-bounds",
          "'" + std::string(name) + "' selects " + std::string(what) + " " +
              std::to_string(value.value) + " outside declared dimension " +
              std::to_string(level) + " [" + std::to_string(high) + ":" +
              std::to_string(low) + "]",
          location));
    };
    const SelectorSyntax& selector = *select->selector;
    switch (selector.kind) {
      case SyntaxKind::BitSelect:
        checkBound(evalConstant(*selector.as<BitSelectSyntax>().expr, scope), "index");
        break;
      case SyntaxKind::SimpleRangeSelect: {
        const auto& range = selector.as<RangeSelectSyntax>();
        if (range.left)
          checkBound(evalConstant(*range.left, scope), "bound");
        if (range.right)
          checkBound(evalConstant(*range.right, scope), "bound");
        break;
      }
      case SyntaxKind::AscendingRangeSelect: {
        // [start +: width] covers start .. start+width-1.
        const auto& range = selector.as<RangeSelectSyntax>();
        const WidthExpr start =
            range.left ? evalConstant(*range.left, scope) : WidthExpr::unknown();
        const WidthExpr width =
            range.right ? evalConstant(*range.right, scope) : WidthExpr::unknown();
        checkBound(start, "start");
        if (start.isConstant() && width.isConstant() && width.value > 0) {
          checkBound(WidthExpr::constant(start.value + width.value - 1), "bound");
        }
        break;
      }
      case SyntaxKind::DescendingRangeSelect: {
        // [start -: width] covers start-width+1 .. start.
        const auto& range = selector.as<RangeSelectSyntax>();
        const WidthExpr start =
            range.left ? evalConstant(*range.left, scope) : WidthExpr::unknown();
        const WidthExpr width =
            range.right ? evalConstant(*range.right, scope) : WidthExpr::unknown();
        checkBound(start, "start");
        if (start.isConstant() && width.isConstant() && width.value > 0) {
          checkBound(WidthExpr::constant(start.value - width.value + 1), "bound");
        }
        break;
      }
      default:
        break;
    }
  }
}

/// Module-level declared select levels plus the comparison environment used
/// when a select targets an explicitly sized signal.
struct DeclaredBoundsContext {
  const std::map<std::string, std::vector<DeclaredDimension>>* shapes = nullptr;
  const std::set<std::string>* explicitWidths = nullptr;
  const ParamEnv* values = nullptr;
  const Scope* moduleScope = nullptr;
};

/// Checks a select chain against declared packed levels, folding symbolic
/// bounds through @a values. Reports one error per offending select.
void checkDeclaredSelectBounds(
    std::string_view name,
    const std::vector<const ElementSelectSyntax*>& selects,
    const std::vector<DeclaredDimension>& dimensions, const Scope& scope,
    const ParamEnv* values, std::vector<Diagnostic>& diagnostics) {
  auto numeric = [&](const ExpressionSyntax& expr) -> std::optional<int64_t> {
    const WidthExpr value = evalConstant(expr, scope);
    if (values)
      return values->substitute(value).constantValue();
    return value.isConstant() ? std::optional<int64_t>(value.value) : std::nullopt;
  };
  for (size_t level = 0; level < selects.size(); ++level) {
    const ElementSelectSyntax* select = selects[level];
    if (!select->selector)
      continue;
    const slang::SourceLocation location = select->getFirstToken().location();
    if (level >= dimensions.size()) {
      diagnostics.push_back(Diagnostic::error(
          "mhdl::infer.mda-select-out-of-bounds",
          "'" + std::string(name) + "' selects level " + std::to_string(level) +
              " but its declared packed shape has only " +
              std::to_string(dimensions.size()) + " level(s)",
          location));
      return;
    }
    const DeclaredDimension& dimension = dimensions[level];
    const std::optional<int64_t> width =
        values ? values->substitute(dimension.width).constantValue()
               : (dimension.width.isConstant()
                      ? std::optional<int64_t>(dimension.width.value)
                      : std::nullopt);
    if (!dimension.low || !width)
      continue;
    const int64_t low = *dimension.low;
    const int64_t high = low + *width - 1;
    auto checkBound = [&](const std::optional<int64_t>& value,
                          std::string_view what) -> bool {
      if (!value || (*value >= low && *value <= high))
        return true;
      diagnostics.push_back(Diagnostic::error(
          "mhdl::infer.mda-select-out-of-bounds",
          "'" + std::string(name) + "' selects " + std::string(what) + " " +
              std::to_string(*value) + " outside declared dimension " +
              std::to_string(level) + " [" + std::to_string(high) + ":" +
              std::to_string(low) + "]",
          location));
      return false;
    };
    const SelectorSyntax& selector = *select->selector;
    switch (selector.kind) {
      case SyntaxKind::BitSelect:
        checkBound(numeric(*selector.as<BitSelectSyntax>().expr), "index");
        break;
      case SyntaxKind::SimpleRangeSelect: {
        const auto& range = selector.as<RangeSelectSyntax>();
        if (range.left && !checkBound(numeric(*range.left), "bound"))
          break;
        if (range.right)
          checkBound(numeric(*range.right), "bound");
        break;
      }
      case SyntaxKind::AscendingRangeSelect: {
        const auto& range = selector.as<RangeSelectSyntax>();
        const std::optional<int64_t> start =
            range.left ? numeric(*range.left) : std::nullopt;
        const std::optional<int64_t> step =
            range.right ? numeric(*range.right) : std::nullopt;
        if (!checkBound(start, "start"))
          break;
        if (start && step && *step > 0)
          checkBound(*start + *step - 1, "bound");
        break;
      }
      case SyntaxKind::DescendingRangeSelect: {
        const auto& range = selector.as<RangeSelectSyntax>();
        const std::optional<int64_t> start =
            range.left ? numeric(*range.left) : std::nullopt;
        const std::optional<int64_t> step =
            range.right ? numeric(*range.right) : std::nullopt;
        if (!checkBound(start, "start"))
          break;
        if (start && step && *step > 0)
          checkBound(*start - *step + 1, "bound");
        break;
      }
      default:
        break;
    }
  }
}

/// Width of one part-select selector, accepting ascending constant ranges.
/// Symbolic bounds assume descending orientation, matching selectChainWidth.
std::optional<WidthExpr> rangeSelectorWidth(const SelectorSyntax& selector,
                                            const Scope& scope) {
  switch (selector.kind) {
    case SyntaxKind::SimpleRangeSelect: {
      const auto& range = selector.as<RangeSelectSyntax>();
      if (!range.left || !range.right)
        return std::nullopt;
      WidthExpr left = evalConstant(*range.left, scope);
      WidthExpr right = evalConstant(*range.right, scope);
      if (left.isUnknown() || right.isUnknown())
        return std::nullopt;
      if (left.isConstant() && right.isConstant()) {
        const int64_t lhs = left.value;
        const int64_t rhs = right.value;
        return WidthExpr::constant(lhs >= rhs ? lhs - rhs + 1 : rhs - lhs + 1);
      }
      return WidthExpr::add(WidthExpr::sub(std::move(left), std::move(right)),
                            WidthExpr::constant(1));
    }
    case SyntaxKind::AscendingRangeSelect:
    case SyntaxKind::DescendingRangeSelect: {
      const auto& range = selector.as<RangeSelectSyntax>();
      if (!range.right)
        return std::nullopt;
      WidthExpr width = evalConstant(*range.right, scope);
      if (width.isUnknown())
        return std::nullopt;
      return width;
    }
    default:
      return std::nullopt;
  }
}

std::optional<WidthExpr> productShape(const std::vector<WidthExpr>& dims, size_t from) {
  WidthExpr total = WidthExpr::constant(1);
  for (size_t i = from; i < dims.size(); ++i) {
    if (dims[i].isUnknown() || dims[i].containsUnknown())
      return std::nullopt;
    total = WidthExpr::mul(std::move(total), dims[i]);
  }
  return total;
}

/// Selected packed type of an explicitly declared multi-dimensional packed
/// lvalue. Only bit-select chains keep a dimension list; a part-select flattens
/// the value and only its width is known.
struct LhsSelection {
  /// Remaining packed dimensions (outermost first). The 1-bit element width is
  /// implicit in an inferred shape and is dropped.
  std::optional<std::vector<WidthExpr>> shape;
  /// Flat selected width (also set for a dimension list).
  std::optional<WidthExpr> width;
};

LhsSelection declaredMdaSelection(const ExpressionSyntax& expr, const Scope& scope) {
  LhsSelection result;
  const std::optional<std::string> baseName = selectChainBase(expr);
  if (!baseName)
    return result;
  const NameClass kind = scope.resolve(*baseName);
  if (kind != NameClass::ModuleSignal && kind != NameClass::Local)
    return result;
  const DataTypeSyntax* type = kind == NameClass::Local ? scope.localType(*baseName)
                                                        : scope.signalType(*baseName);
  if (!type)
    return result;
  const std::optional<std::vector<WidthExpr>> declared =
      packedTypeShape(*type, scope, nullptr);
  if (!declared || declared->size() <= 2)
    return result;

  std::vector<WidthExpr> remaining = *declared;
  const std::vector<const ElementSelectSyntax*> selects = selectChainOf(expr);
  for (size_t index = 0; index < selects.size(); ++index) {
    const ElementSelectSyntax* select = selects[index];
    if (!select->selector)
      return result;
    const SelectorSyntax& selector = *select->selector;
    if (selector.kind == SyntaxKind::BitSelect) {
      if (remaining.empty())
        return result;
      remaining.erase(remaining.begin());
      continue;
    }
    // A part-select may only be the final select (SystemVerilog
    // SelectAfterRangeSelect); the illegal chain is diagnosed by width
    // inference, not here.
    if (index + 1 != selects.size())
      return result;
    const std::optional<WidthExpr> rangeWidth = rangeSelectorWidth(selector, scope);
    if (!rangeWidth || remaining.empty())
      return result;
    const std::optional<WidthExpr> rest = productShape(remaining, 1);
    if (!rest)
      return result;
    result.width = WidthExpr::mul(*rangeWidth, *rest);
    return result;
  }
  if (!remaining.empty() && remaining.back().isConstant() &&
      remaining.back().value == 1) {
    remaining.pop_back();
  }
  result.shape = remaining;
  result.width = productShape(remaining, 0);
  return result;
}

/// Merges the shape an RHS select chain requires given the lvalue's remaining
/// packed type, and checks an explicitly declared RHS against that shape.
///
/// For `assign var[1][2] = mda_in[2]` the lvalue remains `{4, 5}`; the select
/// at index 2 additionally needs an outer dimension of at least 3, so
/// `mda_in` must be `{3, 4, 5}`. The dimensions contributed by the lvalue are
/// exact: the selected value must have that remaining shape.
void recordContextualShapeEvidence(const LhsSelection& lhsSelection,
                                   const ExpressionSyntax& rhs, const Scope& scope,
                                   std::map<std::string, InferredShapeState>& bases,
                                   const ParamEnv* values,
                                   std::vector<Diagnostic>& diagnostics) {
  if (!lhsSelection.shape && !lhsSelection.width)
    return;
  const std::optional<std::string> rhsBase = selectChainBase(rhs);
  if (!rhsBase)
    return;
  const std::vector<const ElementSelectSyntax*> selects = selectChainOf(rhs);
  if (selects.empty())
    return;
  // A part-select flattens the selected value, so it has no remaining
  // dimension list to compare. The per-select lower bounds still apply.
  for (const ElementSelectSyntax* select : selects) {
    if (!select->selector || select->selector->kind != SyntaxKind::BitSelect)
      return;
  }
  const slang::SourceLocation location = selects.front()->getFirstToken().location();
  const NameClass kind = scope.resolve(*rhsBase);
  if (kind == NameClass::ModuleSignal || kind == NameClass::Local) {
    // An explicit declaration cannot be extended: its selected value must
    // already have the lvalue's remaining shape.
    if (!lhsSelection.shape)
      return;
    const LhsSelection declared = declaredMdaSelection(rhs, scope);
    if (!declared.shape)
      return;
    if (!(*declared.shape == *lhsSelection.shape)) {
      diagnostics.push_back(Diagnostic::error(
          "mhdl::infer.mda-shape-mismatch",
          "declared '" + *rhsBase + "' selects a value with shape " +
              shapeText(*declared.shape) + " but this assignment requires " +
              shapeText(*lhsSelection.shape),
          location));
    }
    return;
  }
  if (kind != NameClass::Unknown)
    return;

  ShapeRequirement required;
  required.location = location;
  size_t unresolvedDimension = 0;
  slang::SourceLocation unresolvedLocation;
  if (!requirementFromSelects(selects, scope, values, required,
                              unresolvedDimension, unresolvedLocation)) {
    InferredShapeState& state = bases[*rhsBase];
    if (!state.failed) {
      reportUnresolvedShape(*rhsBase, unresolvedDimension, unresolvedLocation,
                            diagnostics);
      state.failed = true;
    }
    return;
  }
  if (lhsSelection.shape) {
    // An empty shape is the 1-bit innermost element: the base may have no
    // further trailing dimensions, so the length is fixed too.
    for (const WidthExpr& dimension : *lhsSelection.shape)
      required.dims.push_back(DimensionFact{dimension, /* exact */ true, location});
    required.exactLength = true;
  }
  else if (lhsSelection.width && selects.size() == 1 &&
           !(lhsSelection.width->isConstant() && lhsSelection.width->value == 1)) {
    // Only the selected width is known: a single bit-select leaves exactly one
    // value, so one trailing dimension of that width is the canonical shape.
    required.dims.push_back(
        DimensionFact{*lhsSelection.width, /* exact */ true, location});
    required.exactLength = true;
  }
  mergeShapeRequirement(bases[*rhsBase], required, *rhsBase, values, diagnostics);
}

/// Collects the packed-dimension bounds implied by one select chain.
///
/// Undeclared bases merge one lower-bound fact per selected dimension. A
/// standalone bit-select establishes the bound `index + 1` (a net read at
/// `flags[3]` must be at least 4 bits wide), and a standalone part-select
/// likewise proves the base covers its highest index. The callback receives
/// the lexical scope from the net-graph walker, so a local variable that
/// shadows a module name is never mistaken for an implicit net.
void collectSelectChainEvidence(const ExpressionSyntax& expr, const Scope& scope,
                                std::map<std::string, InferredShapeState>& bases,
                                std::set<std::string>* declaredBases,
                                const DeclaredBoundsContext* declared,
                                std::vector<Diagnostic>& diagnostics) {
  const std::optional<std::string> baseName = selectChainBase(expr);
  if (!baseName)
    return;
  const std::vector<const ElementSelectSyntax*> selects = selectChainOf(expr);
  if (selects.empty())
    return;
  const NameClass kind = scope.resolve(*baseName);
  if (kind != NameClass::Unknown) {
    if (kind == NameClass::ModuleSignal || kind == NameClass::Local) {
      bool checked = false;
      if (kind == NameClass::ModuleSignal && declared && declared->shapes &&
          declared->explicitWidths && declared->moduleScope == &scope &&
          declared->explicitWidths->contains(*baseName)) {
        auto shape = declared->shapes->find(*baseName);
        if (shape != declared->shapes->end()) {
          checkDeclaredSelectBounds(*baseName, selects, shape->second, scope,
                                    declared->values, diagnostics);
          checked = true;
        }
      }
      if (!checked)
        checkDeclaredSelectBounds(*baseName, selects, scope, diagnostics);
      // A width-locked declaration is authoritative. A rangeless module
      // declaration keeps the legacy behavior and widens with its uses;
      // procedure locals never contribute module-level evidence.
      const bool widthLocked =
          kind == NameClass::ModuleSignal && declared && declared->explicitWidths &&
          declared->explicitWidths->contains(*baseName);
      if (widthLocked || kind == NameClass::Local)
        return;
      // A rangeless declaration is widened by its uses but never pinned by
      // them: assignments may still make it wider.
      if (declaredBases)
        declaredBases->insert(*baseName);
    }
    else {
      return;
    }
  }
  const bool singleSelect = selects.size() == 1;

  ShapeRequirement required;
  size_t unresolvedDimension = 0;
  slang::SourceLocation unresolvedLocation;
  if (!requirementFromSelects(selects, scope, declared ? declared->values : nullptr,
                              required, unresolvedDimension,
                              unresolvedLocation)) {
    // An unresolvable standalone part-select adds no evidence and no new
    // diagnostic; a multi-select chain has always required normalizable
    // bounds, so keep the diagnostic at the first offending select.
    if (singleSelect)
      return;
    InferredShapeState& state = bases[*baseName];
    if (!state.failed) {
      reportUnresolvedShape(*baseName, unresolvedDimension, unresolvedLocation,
                            diagnostics);
      state.failed = true;
    }
    return;
  }
  required.location = selects.front()->getFirstToken().location();
  mergeShapeRequirement(bases[*baseName], required, *baseName,
                        declared ? declared->values : nullptr, diagnostics);
}

/// Converts the final inferred shape into a canonical packed shape and its
/// range text (inner text without outer brackets, dims joined by `][`, matching
/// PortInfo.widthExpr: `2:0][4:0`). Returns false when the base cannot be
/// inferred or a conflict was already reported.
bool buildInferredShape(const InferredShapeState& state, std::string_view name,
                        std::vector<WidthExpr>& shape, std::string& text,
                        std::vector<Diagnostic>& diagnostics) {
  shape.clear();
  text.clear();
  if (state.failed || state.dims.empty())
    return false;
  WidthExpr total = WidthExpr::constant(1);
  for (size_t dimension = 0; dimension < state.dims.size(); ++dimension) {
    const DimensionFact& dim = state.dims[dimension];
    if (dim.width.isUnknown() || dim.width.containsUnknown()) {
      reportUnresolvedShape(name, dimension, dim.location, diagnostics);
      return false;
    }
    if (dim.width.isConstant() && dim.width.value <= 0) {
      diagnostics.push_back(Diagnostic::error(
          "mhdl::infer.mda-shape-unresolved",
          "dimension " + std::to_string(dimension) + " of undeclared '" +
              std::string(name) + "' has a non-positive width",
          dim.location));
      return false;
    }
    std::string range = widthRangeText(dim.width);
    if (range.empty()) {
      if (!(dim.width.isConstant() && dim.width.value == 1)) {
        diagnostics.push_back(Diagnostic::error(
            "mhdl::infer.mda-shape-unresolved",
            "cannot spell dimension " + std::to_string(dimension) +
                " of undeclared '" + std::string(name) + "' as a packed range",
            dim.location));
        return false;
      }
      range = "0:0";
    }
    if (!text.empty())
      text += "][";
    text += range;
    total = WidthExpr::mul(std::move(total), dim.width);
    shape.push_back(dim.width);
  }
  if (total.isUnknown() || total.containsUnknown())
    return false;
  return true;
}

/// True when @a expr selects a multi-dimensional packed value: either the
/// chain has more than one select, or it selects a declared type with more than
/// one packed dimension. Single-dimension part-selects keep the historical
/// whole-declaration width comparison.
bool isMultiDimensionalSelect(const ExpressionSyntax& expr, const Scope& scope) {
  const std::optional<std::string> baseName = selectChainBase(expr);
  const std::vector<const ElementSelectSyntax*> selects = selectChainOf(expr);
  if (!baseName || selects.empty())
    return false;
  if (selects.size() > 1)
    return true;

  const NameClass kind = scope.resolve(*baseName);
  const DataTypeSyntax* type = nullptr;
  if (kind == NameClass::ModuleSignal)
    type = scope.signalType(*baseName);
  else if (kind == NameClass::Local)
    type = scope.localType(*baseName);
  if (!type)
    return false;
  const std::optional<std::vector<WidthExpr>> shape =
      packedTypeShape(*type, scope, nullptr);
  // packedTypeShape appends the innermost element width, so a declared type
  // with one packed dimension (`logic [7:0]`) has two entries. Only two or
  // more packed dimensions make a single select an MDA slice; otherwise a
  // select on an unpacked array (`arr[0]`) would be mistaken for a 1-bit
  // packed slice and report a bogus width conflict.
  return shape && shape->size() > 2;
}

/// Records the effective selected width of MDA lvalues. The comparison then
/// uses the selected slice (e.g. 5 bits of a 120-bit array) instead of the
/// whole declaration width.
void resolveConstraintLhsWidths(std::vector<WidthConstraint>& constraints,
                                const Scope& moduleScope,
                                std::vector<Diagnostic>& diagnostics) {
  for (auto& constraint : constraints) {
    if (!constraint.lhs || constraint.fixed)
      continue;
    // A generated assignment lives in its iteration scope: local declarations
    // shadow module names and the genvar is bound there.
    const Scope& scope = constraint.scope ? *constraint.scope : moduleScope;
    if (!isMultiDimensionalSelect(*constraint.lhs, scope))
      continue;
    WidthExpr width = WidthExpr::unknown();
    // A bit-select chain already materialized its remaining shape while its
    // lexical scope was alive; multiplying it avoids re-evaluating the chain.
    if (constraint.lhsSelectedShape) {
      width = WidthExpr::constant(1);
      for (const WidthExpr& dimension : *constraint.lhsSelectedShape) {
        if (dimension.isUnknown()) {
          width = WidthExpr::unknown();
          break;
        }
        width = WidthExpr::mul(std::move(width), dimension);
      }
    }
    if (width.isUnknown())
      width = inferWidth(*constraint.lhs, scope, diagnostics);
    if (width.isUnknown())
      continue;
    constraint.lhsWidth = std::move(width);
    constraint.location = constraint.lhs->getFirstToken().location();
  }
}

/// True when @a width is unknown or mentions a name @a params does not bind.
/// Such a width (e.g. a constant imported from a package outside this
/// compilation unit) must resolve in the generated context; M1 preserves the
/// declared range text and warns instead of substituting a guessed value.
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

} // namespace

/// Initial Phase A width of one declaration.
///
/// `nonport` declarations are internal signals with an inferred width: they
/// start unresolved (the legacy 1-bit default) and widen with their drivers.
/// A ranged `nonport [2:0] name;` declares its packed width explicitly.
WidthExpr declarationWidth(const DeclIR& decl, const Scope& scope,
                           std::vector<Diagnostic>& diagnostics) {
  if (decl.isInterface)
    return WidthExpr::unknown();
  // Compiler-generated FSM symbols are declared by the FSM lowering with a
  // fixed width: one bit per state for the state constants/registers, 32 for
  // the integer state indices.
  if (decl.compilerGenerated && decl.generatedWidth > 0)
    return WidthExpr::constant(decl.generatedWidth);
  if (decl.packedDimensions && !decl.packedDimensions->empty())
    return packedDimensionsWidth(*decl.packedDimensions, scope, &diagnostics);
  if (!decl.type)
    return WidthExpr::unknown();
  // Declarator (unpacked) dimensions are storage shape, not packed width: the
  // width resolution below proceeds on the type/packed range alone.
  // A typedef resolved through the module database carries its packed range.
  // Inline struct/union/enum types fall through to the syntax-based width.
  if (decl.isTyped && decl.typeResolved) {
    // A packed selector on a named type is a packed array of the typedef: the
    // base width is multiplied by every selector dimension (constant or
    // symbolic), so the declaration width is not the bare typedef width.
    if (decl.type && namedTypeSelectorCount(*decl.type) > 0)
      return typeWidth(*decl.type, scope, &diagnostics);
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
  if (decl.isTyped && !decl.typeName.empty()) {
    // A module-body typedef is sized from the local type table (a bare local
    // type has no database definition); a failed local definition stays
    // unresolved instead of falling back to a same-named IB typedef.
    if (decl.type && decl.typePackage.empty() &&
        findLocalTypeInfo(scope, decl.typeName) != nullptr)
      return typeWidth(*decl.type, scope, &diagnostics);
    return WidthExpr::unknown();
  }
  return typeWidth(*decl.type, scope, &diagnostics);
}

namespace {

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
  if (IntegerTypeSyntax::isKind(type.kind)) {
    // Keep the signing: `input logic signed [3:0] a;` and
    // `input int unsigned u;` change meaning without it.
    const auto& integer = type.as<IntegerTypeSyntax>();
    std::string text(integer.keyword.valueText());
    if (integer.signing)
      text += " " + std::string(integer.signing.valueText());
    return text;
  }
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

} // namespace

// Interface inference is shared with generate.cpp, so the registry and the
// resolver live at namespace scope (declared in infer.hh). Their helpers stay
// internal to this translation unit.
static const mhdlc::PortInfo* findInstancePort(const mhdlc::ModuleInterface& interface,
                                               std::string_view name) {
  for (const auto& port : interface.ports) {
    if (port.name == name)
      return &port;
  }
  return nullptr;
}

/// The declared interface name of an interface port. @c typeName is set by the
/// IB parser; @c typeText is the fallback for older metadata.
static std::string interfacePortType(const mhdlc::PortInfo& port) {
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

namespace {

struct InterfaceActualBaseChain {
  std::string name;
  std::vector<const SelectorSyntax*> selectors;
};

/// Base identifier and optional bit-select chain of an interface actual.
std::optional<InterfaceActualBaseChain> interfaceActualBaseChain(
    const ExpressionSyntax& expr) {
  const std::optional<std::string> base = selectChainBase(expr);
  if (!base)
    return std::nullopt;
  InterfaceActualBaseChain chain;
  chain.name = *base;
  const std::vector<const ElementSelectSyntax*> selects = selectChainOf(expr);
  chain.selectors.reserve(selects.size());
  for (const ElementSelectSyntax* select : selects) {
    // An interface array connection selects one array element; a part-select
    // or concatenation is not a valid interface actual.
    if (!select || !select->selector ||
        select->selector->kind != SyntaxKind::BitSelect)
      return std::nullopt;
    chain.selectors.push_back(select->selector);
  }
  return chain;
}

} // namespace

std::optional<InterfaceActual> interfaceActual(const ExpressionSyntax& expr) {
  const ExpressionSyntax* baseExpr = &expr;
  std::string modport;
  if (expr.kind == SyntaxKind::ScopedName) {
    // MetaHDL parses `t.sendmode` and `bus[i].sendmode` as a ScopedName with a
    // dot separator; only one trailing identifier member is a modport
    // candidate. Nested scoped names (`a.b.c`) and indexed members are
    // rejected.
    const auto& scoped = expr.as<ScopedNameSyntax>();
    if (scoped.separator.kind != slang::parsing::TokenKind::Dot ||
        scoped.right->kind != SyntaxKind::IdentifierName)
      return std::nullopt;
    modport = std::string(
        scoped.right->as<IdentifierNameSyntax>().identifier.valueText());
    baseExpr = &*scoped.left;
  }
  else if (expr.kind == SyntaxKind::MemberAccessExpression) {
    // Standard SV postfix `.` form; same single-identifier member rule.
    const auto& access = expr.as<MemberAccessExpressionSyntax>();
    modport = std::string(access.name.valueText());
    baseExpr = &*access.left;
  }
  const std::optional<InterfaceActualBaseChain> chain =
      interfaceActualBaseChain(*baseExpr);
  if (!chain)
    return std::nullopt;
  InterfaceActual actual;
  actual.name = chain->name;
  actual.element = !chain->selectors.empty();
  actual.selectors = chain->selectors;
  actual.modport = std::move(modport);
  return actual;
}

namespace {

struct InterfaceArrayBounds {
  int64_t low = 0;
  int64_t high = 0;
};

/// Parses a folded interface array range run (`4:0`, `0:0][3:0`) into one
/// inclusive [low, high] span per dimension.
std::optional<std::vector<InterfaceArrayBounds>>
parseInterfaceArrayBounds(std::string_view range) {
  if (range.empty())
    return std::nullopt;
  auto parseBound = [](std::string_view bound) -> std::optional<int64_t> {
    while (!bound.empty() &&
           std::isspace(static_cast<unsigned char>(bound.front())))
      bound.remove_prefix(1);
    while (!bound.empty() &&
           std::isspace(static_cast<unsigned char>(bound.back())))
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
  std::vector<InterfaceArrayBounds> result;
  size_t begin = 0;
  while (true) {
    const size_t separator = range.find("][", begin);
    const std::string_view dimension =
        range.substr(begin, separator == std::string_view::npos
                                ? std::string_view::npos
                                : separator - begin);
    const size_t colon = dimension.find(':');
    if (colon == std::string_view::npos ||
        dimension.find(':', colon + 1) != std::string_view::npos)
      return std::nullopt;
    const std::optional<int64_t> left = parseBound(dimension.substr(0, colon));
    const std::optional<int64_t> right = parseBound(dimension.substr(colon + 1));
    if (!left || !right)
      return std::nullopt;
    result.push_back(InterfaceArrayBounds{std::min(*left, *right),
                                          std::max(*left, *right)});
    if (separator == std::string_view::npos)
      break;
    begin = separator + 2;
  }
  return result;
}

/// Reports explicit interface-port element connections whose folded index
/// falls outside the port's declared array range. Declared interface instances
/// are checked by @c InterfaceArrayRegistry::validate once their final range is
/// known. @a evaluator supplies the values a selector can take across the
/// enclosing generate iterations; an unfoldable selector is skipped.
void checkInterfacePortElementBounds(
    const std::vector<InstanceConnection>& connections,
    const std::map<std::string, InferredInterfacePortState>& explicitInterfacePorts,
    const InterfaceIndexEvaluator& evaluator,
    std::vector<Diagnostic>& diagnostics) {
  for (const InstanceConnection& connection : connections) {
    if (!connection.isInterface || !connection.expr ||
        connection.direction != mhdlc::PortDir::Interface)
      continue;
    const std::optional<InterfaceActual> actual = interfaceActual(*connection.expr);
    if (!actual || !actual->element)
      continue;
    const auto port = explicitInterfacePorts.find(actual->name);
    if (port == explicitInterfacePorts.end())
      continue;
    if (port->second.arrayUnknown || port->second.arrayRange.empty())
      continue;
    const std::string& foldedRange = port->second.arrayRange;
    const std::optional<std::vector<InterfaceArrayBounds>> bounds =
        parseInterfaceArrayBounds(foldedRange);
    if (!bounds)
      continue;

    bool reported = false;
    const size_t dimensions = std::min(actual->selectors.size(), bounds->size());
    for (size_t dim = 0; dim < dimensions && !reported; ++dim) {
      const std::optional<std::vector<int64_t>> values =
          evaluator(*actual->selectors[dim]);
      if (!values)
        continue;
      for (const int64_t value : *values) {
        const InterfaceArrayBounds& bound = (*bounds)[dim];
        if (value >= bound.low && value <= bound.high)
          continue;
        diagnostics.push_back(Diagnostic::error(
            "mhdl::infer.interface-array-out-of-bounds",
            "interface array '" + actual->name + "' connection '" +
                printCompact(*connection.expr) + "' uses index " +
                std::to_string(value) +
                ", which is out of bounds for declared range [" + foldedRange +
                "] (dimension " + std::to_string(dim + 1) + " allows " +
                std::to_string(bound.low) + " to " +
                std::to_string(bound.high) + ")",
            connection.location));
        reported = true;
        break;
      }
    }
  }
}

} // namespace

void InterfaceArrayRegistry::record(
    std::string_view instanceName, const std::optional<std::string>& range,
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
    const std::string message =
        state.explicitArray
            ? "interface instance '" + instance.instanceName +
                  "' is declared with array dimension '" + state.range +
                  "' but is connected to a scalar interface port"
            : "interface instance '" + instance.instanceName +
                  "' is connected to both an arrayed interface port ('" +
                  state.range + "') and a scalar interface port";
    diagnostics.push_back(Diagnostic::error(
        "mhdl::infer.interface-array-unresolved", message, instance.location));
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
    const std::string message =
        state.explicitArray
            ? "interface instance '" + instance.instanceName +
                  "' declares array dimension '" + state.range +
                  "' but is connected to an interface port with array dimension '" +
                  *range + "'"
            : "interface instance '" + instance.instanceName +
                  "' is connected to interface ports with conflicting array dimensions '" +
                  state.range + "' and '" + *range + "'";
    diagnostics.push_back(Diagnostic::error(
        "mhdl::infer.interface-array-unresolved", message, instance.location));
    return;
  }
  if (state.array)
    return;

  state.array = true;
  state.range = *range;
  instance.arrayRange = *range;
}

void InterfaceArrayRegistry::recordElement(
    std::string_view instanceName, slang::SourceLocation location,
    std::string expressionText,
    std::vector<std::optional<std::vector<int64_t>>> indexValues) {
  auto it = states_.find(std::string(instanceName));
  if (it == states_.end() || it->second.conflicted)
    return;
  it->second.elementUses.push_back(InterfaceElementUse{
      location, std::move(expressionText), std::move(indexValues)});
}

void InterfaceArrayRegistry::validate(std::vector<Diagnostic>& diagnostics) const {
  for (const auto& [name, state] : states_) {
    if (state.conflicted || state.elementUses.empty())
      continue;
    if (!state.array) {
      const std::string message =
          state.scalar
              ? "interface instance '" + name +
                    "' is used as both a scalar interface and an array element; "
                    "declare an arrayed interface instance"
              : "interface instance '" + name +
                    "' is used as an array element but is not declared with an "
                    "array dimension or connected to an arrayed interface port; "
                    "declare `iface " + name + "[...]();`";
      diagnostics.push_back(Diagnostic::error(
          "mhdl::infer.interface-array-unresolved", message,
          state.elementUses.front().location));
      continue;
    }
    const std::optional<std::vector<InterfaceArrayBounds>> bounds =
        parseInterfaceArrayBounds(state.range);
    if (!bounds)
      continue;
    for (const InterfaceElementUse& use : state.elementUses) {
      bool reported = false;
      const size_t dimensions =
          std::min(use.indexValues.size(), bounds->size());
      for (size_t dim = 0; dim < dimensions && !reported; ++dim) {
        if (!use.indexValues[dim])
          continue;
        for (const int64_t value : *use.indexValues[dim]) {
          const InterfaceArrayBounds& bound = (*bounds)[dim];
          if (value >= bound.low && value <= bound.high)
            continue;
          diagnostics.push_back(Diagnostic::error(
              "mhdl::infer.interface-array-out-of-bounds",
              "interface array '" + name + "' connection '" +
                  use.expressionText + "' uses index " + std::to_string(value) +
                  ", which is out of bounds for declared range [" +
                  state.range + "] (dimension " + std::to_string(dim + 1) +
                  " allows " + std::to_string(bound.low) + " to " +
                  std::to_string(bound.high) + ")",
              use.location));
          reported = true;
          break;
        }
      }
    }
  }
}

/// Diagnostic for an interface actual that is neither an interface instance
/// name or array element nor a modport selection of the interface definition.
static std::string unresolvedInterfaceActualMessage(
    const mhdlc::ModuleInterface& moduleInterface,
    const InstanceConnection& connection, const ExpressionSyntax& expr) {
  return "interface port '" + connection.portName + "' of module '" +
         moduleInterface.name +
         "' requires an interface instance name or array element, or a "
         "modport selection, got '" +
         printCompact(expr) + "'";
}

/// Resolves the interface connections of one module instance and tags the
/// validated ones with @c isInterface / the instance name.
///
/// A connection name that is not a declared interface instance infers an
/// interface port of the enclosing module (recorded in @a inferredPorts), so
/// the interface is propagated upward instead of failing. A name the module
/// already declares as a signal or parameter cannot become an interface port.
///
/// Arrayed interface ports are validated exactly like scalar ones and then
/// claim an array range on the interface instance or the inferred port,
/// derived from the module port's unpacked dimensions after substituting
/// @a params. Every simple range is folded independently and the run is kept
/// in source order. A dimension that does not fold to constants, or that the
/// IB parser could not reduce to simple ranges, is fatal
/// (`mhdl::infer.interface-array-unresolved`).
void resolveInterfaceConnections(
    const mhdlc::ModuleInterface& moduleInterface,
    std::vector<InstanceConnection>& connections,
    const std::map<std::string, std::string>& interfaceInstanceTypes,
    const std::map<std::string, InferredInterfacePortState>& explicitInterfacePorts,
    const ParamEnv& params, InterfaceArrayRegistry& arrays, const Scope& scope,
    std::map<std::string, InferredInterfacePortState>& inferredPorts,
    const mhdlc::ModuleDB& db, std::vector<Diagnostic>& diagnostics,
    const InterfaceIndexEvaluator* indexEvaluator) {
  for (auto& connection : connections) {
    if (connection.direction != mhdlc::PortDir::Interface)
      continue;
    const mhdlc::PortInfo* port =
        findInstancePort(moduleInterface, connection.portName);
    if (!port)
      continue;

    // An explicitly unconnected interface port (empty `.port()`, an unmatched
    // wildcard `.*`, an omitted ordered actual, or an undeclared implicit
    // named `.name`) stays unconnected. Only a legacy default connection for
    // a port omitted from a MetaHDL list connects the same-name instance, or
    // propagates the child interface port upward when no declaration exists.
    if (!connection.expr && connection.unconnected &&
        connection.kind != ConnectionKind::Default) {
      if (connection.kind == ConnectionKind::Wildcard &&
          !connection.usesDefault) {
        diagnostics.push_back(Diagnostic::warning(
            "mhdl::infer.unconnected-interface-port",
            "interface port '" + connection.portName + "' of module '" +
                moduleInterface.name +
                "' is not connected by wildcard '.*' and stays unconnected; "
                "lowering emits '.port()', which downstream SystemVerilog "
                "elaboration rejects",
            connection.location));
      }
      continue;
    }

    const std::string portType = interfacePortType(*port);
    std::string instanceName;
    bool elementSelection = false;
    std::vector<const SelectorSyntax*> selectors;
    std::string actualModport;
    if (connection.expr) {
      const std::optional<InterfaceActual> actual =
          interfaceActual(*connection.expr);
      if (!actual) {
        diagnostics.push_back(Diagnostic::error(
            "mhdl::infer.unresolved-interface",
            unresolvedInterfaceActualMessage(moduleInterface, connection,
                                             *connection.expr),
            connection.location));
        continue;
      }
      instanceName = actual->name;
      elementSelection = actual->element;
      selectors = actual->selectors;
      actualModport = actual->modport;
    }
    else {
      // Default connection: the port name names the interface instance.
      instanceName = connection.portName;
    }

    const auto instance = interfaceInstanceTypes.find(instanceName);
    const bool declaredInstance = instance != interfaceInstanceTypes.end();
    const auto explicitPort = explicitInterfacePorts.find(instanceName);
    const bool declaredPort = explicitPort != explicitInterfacePorts.end();
    if (declaredInstance && declaredPort) {
      diagnostics.push_back(Diagnostic::error(
          "mhdl::infer.unresolved-interface",
          "interface port '" + connection.portName + "' of module '" +
              moduleInterface.name + "' is connected to '" + instanceName +
              "', which is declared as both an interface instance and an interface port",
          connection.location));
      continue;
    }
    if (declaredInstance && instance->second != portType) {
      diagnostics.push_back(Diagnostic::error(
          "mhdl::infer.interface-type-mismatch",
          "interface instance '" + instanceName + "' has type '" + instance->second +
              "' but port '" + connection.portName + "' of module '" +
              moduleInterface.name + "' requires type '" + portType + "'",
          connection.location));
      continue;
    }
    if (declaredPort) {
      const InferredInterfacePortState& state = explicitPort->second;
      if (!state.type.empty() && state.type != portType) {
        diagnostics.push_back(Diagnostic::error(
            "mhdl::infer.interface-type-mismatch",
            "interface port '" + instanceName + "' has type '" + state.type +
                "' but port '" + connection.portName + "' of module '" +
                moduleInterface.name + "' requires type '" + portType + "'",
            connection.location));
        continue;
      }
      if (!state.modportInvalid && !state.modport.empty() &&
          !port->modport.empty() && state.modport != port->modport) {
        diagnostics.push_back(Diagnostic::error(
            "mhdl::infer.modport-mismatch",
            "interface port '" + instanceName + "' declares modport '" +
                state.modport + "' but port '" + connection.portName +
                "' of module '" + moduleInterface.name + "' requires modport '" +
                port->modport + "'",
            connection.location));
        continue;
      }
    }

    // An undeclared name becomes an interface port of the enclosing module,
    // but only when it is genuinely new: a module signal or parameter of the
    // same name must not be reused as an interface.
    if (!declaredInstance && !declaredPort &&
        scope.resolve(instanceName) != NameClass::Unknown) {
      const std::string declaredType = portType.empty() ? "interface" : portType;
      diagnostics.push_back(Diagnostic::error(
          "mhdl::infer.unresolved-interface",
          "interface port '" + connection.portName + "' of module '" +
              moduleInterface.name + "' is connected to '" + instanceName +
              "', which is declared as a signal; declare `" + declaredType + " " +
              instanceName + "();` instead",
          connection.location));
      continue;
    }

    // Validate the child port's formal modport and any actual-selected
    // modport against the interface definition. The definition is needed when
    // either side names a modport and also confirms that a trailing member on
    // a modport-restricted explicit port is really a modport before reporting
    // a reselection.
    if (!port->modport.empty() || !actualModport.empty()) {
      std::string definitionType = portType;
      if (definitionType.empty()) {
        if (declaredInstance)
          definitionType = instance->second;
        else if (declaredPort)
          definitionType = explicitPort->second.type;
      }
      const mhdlc::IbInterfaceInfo* definition = db.findInterface(definitionType);
      if (!definition && !definitionType.empty()) {
        // Interface definitions load lazily through the module lookup (the
        // source index is keyed by file stem); force the load before
        // validating a modport that only an inferred port references.
        const_cast<mhdlc::ModuleDB&>(db).find(definitionType);
        definition = db.findInterface(definitionType);
      }
      if (!definition) {
        if (!port->modport.empty()) {
          diagnostics.push_back(Diagnostic::error(
              "mhdl::infer.interface-definition-not-found",
              "port '" + connection.portName + "' of module '" + moduleInterface.name +
                  "' requires interface '" + definitionType + "' with modport '" +
                  port->modport + "', but no interface definition was found",
              connection.location));
        }
        else {
          diagnostics.push_back(Diagnostic::error(
              "mhdl::infer.interface-definition-not-found",
              "port '" + connection.portName + "' of module '" + moduleInterface.name +
                  "' selects modport '" + actualModport + "' of interface '" +
                  definitionType + "', but no interface definition was found",
              connection.location));
        }
        continue;
      }
      if (!port->modport.empty()) {
        if (!interfaceHasModport(*definition, port->modport)) {
          diagnostics.push_back(Diagnostic::error(
              "mhdl::infer.modport-mismatch",
              "port '" + connection.portName + "' of module '" + moduleInterface.name +
                  "' requires modport '" + port->modport + "' which interface '" +
                  definitionType + "' does not define",
              connection.location));
          continue;
        }
      }
      if (!actualModport.empty()) {
        if (!interfaceHasModport(*definition, actualModport)) {
          // A suffix that does not name a modport stays a compound actual.
          diagnostics.push_back(Diagnostic::error(
              "mhdl::infer.unresolved-interface",
              unresolvedInterfaceActualMessage(moduleInterface, connection,
                                               *connection.expr),
              connection.location));
          continue;
        }
        // Selecting a defined modport on an interface port that already
        // declares a modport is illegal SystemVerilog (InvalidModportAccess),
        // even when both name the same modport.
        if (declaredPort && !explicitPort->second.modportInvalid &&
            !explicitPort->second.modport.empty()) {
          diagnostics.push_back(Diagnostic::error(
              "mhdl::infer.modport-mismatch",
              "interface port '" + instanceName + "' already declares modport '" +
                  explicitPort->second.modport +
                  "'; connection cannot select modport '" + actualModport + "'",
              connection.location));
          continue;
        }
        if (!port->modport.empty() && actualModport != port->modport) {
          diagnostics.push_back(Diagnostic::error(
              "mhdl::infer.modport-mismatch",
              "interface instance '" + instanceName + "' selects modport '" +
                  actualModport + "', but port '" + connection.portName +
                  "' of module '" + moduleInterface.name + "' requires modport '" +
                  port->modport + "'",
              connection.location));
          continue;
        }
      }
    }

    // Required array shape of the child port, after folding with the instance
    // parameters. A missing/unsupported dimension stays unresolved.
    std::optional<std::string> arrayRange;
    if (port->arrayDimUnknown) {
      diagnostics.push_back(Diagnostic::error(
          "mhdl::infer.interface-array-unresolved",
          "interface port '" + connection.portName + "' of module '" +
              moduleInterface.name +
              "' has an unpacked array dimension that cannot be reduced to a "
              "range (unsized, associative, queue or indexed part-select); "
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

    if (elementSelection) {
      // `bus[i]` supplies one interface element. The child port must accept a
      // scalar interface, and the base must be a declared array.
      if (arrayRange) {
        diagnostics.push_back(Diagnostic::error(
            "mhdl::infer.interface-port-conflict",
            "port '" + connection.portName + "' of module '" +
                moduleInterface.name +
                "' requires an arrayed interface, but connection '" +
                printCompact(*connection.expr) + "' selects one element",
            connection.location));
        continue;
      }
      if (declaredPort) {
        if (!explicitPort->second.arrayUnknown &&
            explicitPort->second.arrayRange.empty()) {
          diagnostics.push_back(Diagnostic::error(
              "mhdl::infer.interface-port-conflict",
              "interface port '" + instanceName + "' has no array dimension, "
              "so connection '" + printCompact(*connection.expr) +
                  "' cannot select an element; declare it with an array "
                  "dimension",
              connection.location));
          continue;
        }
      }
      else if (declaredInstance) {
        std::vector<std::optional<std::vector<int64_t>>> indexValues;
        indexValues.reserve(selectors.size());
        for (const SelectorSyntax* selector : selectors) {
          if (!selector || !indexEvaluator)
            indexValues.push_back(std::nullopt);
          else
            indexValues.push_back((*indexEvaluator)(*selector));
        }
        arrays.recordElement(instanceName, connection.location,
                             printCompact(*connection.expr),
                             std::move(indexValues));
      }
      else {
        diagnostics.push_back(Diagnostic::error(
            "mhdl::infer.unresolved-interface",
            "interface connection '" + printCompact(*connection.expr) +
                "' selects an array element, but '" + instanceName +
                "' is not declared as an interface instance or interface port; "
                "declare `" +
                (portType.empty() ? std::string("iface") : portType) + " " +
                instanceName + "[...]();`",
            connection.location));
        continue;
      }
    }
    else {
      if (declaredPort && !explicitPort->second.arrayUnknown) {
        const std::string requiredRange = arrayRange.value_or(std::string());
        if (explicitPort->second.arrayRange != requiredRange) {
          const std::string declaredShape = explicitPort->second.arrayRange.empty()
                                                ? "scalar"
                                                : "'" + explicitPort->second.arrayRange + "'";
          const std::string requiredShape = requiredRange.empty()
                                                ? "scalar"
                                                : "'" + requiredRange + "'";
          diagnostics.push_back(Diagnostic::error(
              "mhdl::infer.interface-port-conflict",
              "interface port '" + instanceName + "' declares array dimension " +
                  declaredShape + " but port '" + connection.portName +
                  "' of module '" + moduleInterface.name + "' requires " +
                  requiredShape,
              connection.location));
          continue;
        }
      }

      // An undeclared connection name infers (or agrees with) an interface
      // port of the enclosing module. Every use must ask for the same type
      // and array dimension, because one SV port declaration backs them all.
      // A bare actual propagates the child's formal modport onto the inferred
      // port (existing behavior), while an explicit modport selection requires
      // an unqualified port so each connection can name its own selection:
      // the first explicit selection downgrades a previously inferred modport
      // and later bare actuals do not re-add one.
      if (!declaredInstance && !declaredPort) {
        const std::string range = arrayRange.value_or(std::string());
        const bool explicitModport = !actualModport.empty();
        auto it = inferredPorts.find(instanceName);
        if (it == inferredPorts.end()) {
          InferredInterfacePortState state{
              portType,
              explicitModport ? std::string() : port->modport,
              range, connection.location};
          state.modportUnqualified = explicitModport;
          inferredPorts.emplace(instanceName, std::move(state));
        }
        else {
          InferredInterfacePortState& state = it->second;
          if (state.type != portType || state.arrayRange != range) {
            diagnostics.push_back(Diagnostic::error(
                "mhdl::infer.interface-port-conflict",
                "interface port '" + instanceName +
                    "' is inferred with conflicting types, modports or array "
                    "dimensions by multiple instance connections",
                connection.location));
            continue;
          }
          if (explicitModport) {
            state.modport.clear();
            state.modportUnqualified = true;
          }
          else if (!state.modportUnqualified &&
                   state.modport != port->modport) {
            diagnostics.push_back(Diagnostic::error(
                "mhdl::infer.interface-port-conflict",
                "interface port '" + instanceName +
                    "' is inferred with conflicting types, modports or array "
                    "dimensions by multiple instance connections",
                connection.location));
            continue;
          }
        }
      }
      if (declaredInstance)
        arrays.record(instanceName, arrayRange, diagnostics);
    }

    connection.isInterface = true;
    connection.netName = instanceName;
    connection.modport = actualModport;
    if (!elementSelection)
      connection.expr = nullptr;
    connection.constantText.clear();
    connection.plainNet = false;
    connection.explicitSlice = false;
    connection.unconnected = false;
  }

  if (indexEvaluator) {
    checkInterfacePortElementBounds(connections, explicitInterfacePorts,
                                    *indexEvaluator, diagnostics);
  }
}

namespace {

/// True when @a node mentions one of @a names as an identifier. Used to keep
/// interface references (`bus.req`) out of the oracle module, where the
/// interface instance/port is not declared and slang would report
/// UndeclaredIdentifier for the whole query.
bool mentionsName(const SyntaxNode& node, const std::set<std::string>& names) {
  switch (node.kind) {
    case SyntaxKind::IdentifierName:
      return names.contains(std::string(
          node.as<IdentifierNameSyntax>().identifier.valueText()));
    case SyntaxKind::IdentifierSelectName:
      return names.contains(std::string(
          node.as<IdentifierSelectNameSyntax>().identifier.valueText()));
    default:
      break;
  }
  for (uint32_t i = 0; i < node.getChildCount(); ++i) {
    if (const SyntaxNode* child = node.childNode(i)) {
      if (mentionsName(*child, names))
        return true;
    }
  }
  return false;
}

/// Compilation-unit declarations and the module body of an oracle probe.
struct OracleBody {
  /// Declarations emitted before the synthesized module (packages).
  std::string preamble;
  std::string body;
};

/// Assembles a SystemVerilog module body for the oracle. MetaHDL-only
/// constructs (ff/fsm/control/raw code/instances) are skipped; packages are
/// hoisted out of the module and ports/nonports become internal declarations.
/// Statements mentioning an interface reference are skipped too: the oracle
/// module has no interface instance or port declaration to resolve them.
/// Returns an empty body when there is nothing slang can elaborate.
OracleBody buildOracleBody(const MetaHDLModuleSyntax& unit, const ModuleIR& ir,
                           const std::set<std::string>& interfaceNames,
                           const PackageDeclarations& externalDeclarations,
                           const std::vector<std::string>& globalDeclarations) {
  OracleBody result;
  std::string& preamble = result.preamble;
  std::string& body = result.body;
  for (const auto& [name, declarationText] : externalDeclarations)
    preamble += declarationText + "\n";
  for (const auto& declarationText : globalDeclarations)
    preamble += declarationText + "\n";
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
        if (!containsMetaHDL(*member) &&
            !mentionsName(*member, interfaceNames))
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
      case SyntaxKind::MetaHDLForcePortDeclaration:
        body += oraclePortDeclaration(
            *member->as<MetaHDLForcePortDeclarationSyntax>().declaration);
        break;
      case SyntaxKind::MetaHDLNonPortDeclaration: {
        // A widthless nonport is provided by the tentative declarations; a
        // ranged nonport is a fixed-width declaration that must be visible to
        // the oracle like any other internal net.
        auto& decl = member->as<MetaHDLNonPortDeclarationSyntax>();
        if (decl.dimensions.empty())
          break;
        std::string text = "  logic";
        for (const VariableDimensionSyntax* dimension : decl.dimensions) {
          if (dimension)
            text += " " + printCompact(*dimension);
        }
        text += " ";
        text += decl.name.valueText();
        text += ";\n";
        body += text;
        break;
      }
      default:
        // MetaHDL constructs and SV members the oracle does not need.
        break;
    }
  }
  // Compiler-generated FSM symbols are declared by lowering, so they have no
  // source member of their own. The oracle body must still declare them:
  // user code inside a procedural block may read `ctrl_fsm_cs`/`_RUN_`, and an
  // undeclared identifier there fails the whole oracle query.
  for (const auto& decl : ir.decls) {
    if (!decl.compilerGenerated || decl.generatedWidth == 0)
      continue;
    body += "  logic [" + std::to_string(decl.generatedWidth - 1) + ":0] " +
            decl.name + ";\n";
  }
  return result;
}

/// Assembles the module body for a constant-expression probe. Only declarations
/// a function body can reference are kept (packages, imports, typedefs and
/// subroutines); nets, ports, instances, procedural blocks and the original
/// parameter declarations are excluded. Concrete constant bindings are then
/// re-emitted as localparams; unbound names are omitted so a function that
/// references one makes slang elaboration fail instead of silently using a
/// default parameter value.
OracleBody buildConstantOracleBody(
    const MetaHDLModuleSyntax& unit, const ModuleIR& ir, const ParamEnv& values,
    const PackageDeclarations& externalDeclarations,
    const std::vector<std::string>& globalDeclarations) {
  std::map<std::string, const ParamIR*> paramByName;
  for (const auto& param : ir.params)
    paramByName.emplace(param.name, &param);
  OracleBody result;
  std::string& preamble = result.preamble;
  std::string& body = result.body;
  for (const auto& [name, declarationText] : externalDeclarations)
    preamble += declarationText + "\n";
  for (const auto& declarationText : globalDeclarations)
    preamble += declarationText + "\n";
  for (auto* member : unit.members) {
    switch (member->kind) {
      case SyntaxKind::PackageDeclaration:
        if (!containsMetaHDL(*member))
          preamble += printCompact(*member) + "\n";
        break;
      case SyntaxKind::PackageImportDeclaration:
      case SyntaxKind::TypedefDeclaration:
      case SyntaxKind::ForwardTypedefDeclaration:
      case SyntaxKind::FunctionDeclaration:
      case SyntaxKind::TaskDeclaration:
        if (!containsMetaHDL(*member))
          body += printCompact(*member) + "\n";
        break;
      default:
        break;
    }
  }
  for (const auto& [name, value] : values.values()) {
    if (!value.isConstant())
      continue;
    // Preserve the declared parameter type/width/signedness (for example a
    // `parameter [7:0] P` used by `$bits(P)`), while untyped parameters keep
    // the historical 32-bit integer default.
    std::string typeText = "integer";
    if (const auto it = paramByName.find(name);
        it != paramByName.end() && it->second->type) {
      const DataTypeSyntax& type = *it->second->type;
      bool declared = true;
      if (type.kind == SyntaxKind::ImplicitType) {
        const auto& implicit = type.as<ImplicitTypeSyntax>();
        if (!implicit.signing && implicit.dimensions.empty())
          declared = false;
      }
      if (declared)
        typeText = logicDataTypeText(type);
    }
    body += "localparam " + typeText + " " + name + " = " +
            std::to_string(value.value) + ";\n";
  }
  return result;
}

std::vector<TentativeDecl> tentativeDeclarations(
    const std::map<std::string, WidthExpr>& widths,
    const std::set<std::string>& explicitWidths, const NetGraph& graph,
    const std::map<std::string, std::string>& inferredShapeTexts) {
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
    // An undeclared MDA select base must keep its full packed shape in the
    // oracle: a flat `[width-1:0]` declaration would reject `base[i][j]`.
    if (auto shape = inferredShapeTexts.find(name); shape != inferredShapeTexts.end())
      decl.packedDimsText = "[" + shape->second + "]";
    result.push_back(std::move(decl));
  }
  std::sort(result.begin(), result.end(),
            [](const TentativeDecl& a, const TentativeDecl& b) { return a.name < b.name; });
  return result;
}

/// Registers the names an `fsm` / `fsm_nc` block makes available to user code.
///
/// Lowering emits the one-hot state constants, their integer indices and the
/// `<fsm>_cs` / `<fsm>_ns` state registers itself (lower_fsm.cpp), so these
/// names are compiler-generated internal symbols by construction. They are
/// registered before the net-graph walk and the width table: a user reference
/// such as `ctrl_fsm_cs[_RUN_]` then resolves as an internal signal instead of
/// inventing an input port, and each symbol carries the fixed width the
/// lowering will declare. The synthetic entries are marked
/// @c compilerGenerated so the declaration section never emits them twice.
void registerFsmGeneratedSymbols(ModuleIR& ir, const std::vector<FsmInfo>& fsms) {
  const auto add = [&ir](const std::string& name, size_t width,
                         slang::SourceLocation location) {
    if (name.empty())
      return;
    // A user declaration of the same name owns the storage decision; the FSM
    // emitter still prints its own declaration, exactly like the legacy
    // compiler's symbol table would report the redefinition.
    if (ir.moduleScope->hasSignal(name) || ir.moduleScope->hasParam(name) ||
        ir.moduleScope->hasSubroutine(name))
      return;
    DeclIR decl;
    decl.kind = DeclIR::Kind::NonPort;
    decl.name = name;
    decl.hasExplicitDirection = true;
    decl.direction = PortDir::NonPort;
    decl.compilerGenerated = true;
    decl.generatedWidth = width;
    decl.location = location;
    ir.decls.push_back(std::move(decl));
    // Registering the name in the module scope keeps width and generate-name
    // resolution on the "known module-level symbol" path.
    ir.moduleScope->addSignal(name, nullptr);
  };

  for (const auto& fsm : fsms) {
    if (fsm.name.empty() || fsm.states.empty())
      continue;
    const size_t stateWidth = fsm.states.size();
    add(fsm.name + "_cs", stateWidth, fsm.location);
    add(fsm.name + "_ns", stateWidth, fsm.location);
    for (const auto& state : fsm.states) {
      add(state.name, stateWidth, state.location);
      // `_<state>_` is a `const int` state index in SystemVerilog output.
      add("_" + state.name + "_", 32, state.location);
    }
  }
}

} // namespace

std::vector<WidthConstraint> instanceWidthConstraints(
    const std::vector<ResolvedInstance>& instances,
    const std::vector<ParamEnv>& instanceEnvs, const Scope& scope,
    std::vector<Diagnostic>& diagnostics,
    const std::function<std::optional<int64_t>(
        const slang::syntax::ExpressionSyntax&, const ParamEnv&)>&
        constantCallEvaluator) {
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
      // A parameter/localparam/genvar actual is a constant expression, not a
      // net; it must not constrain (or invent) a module signal width.
      if (scope.resolve(connection.netName) == NameClass::Param)
        continue;

      WidthExpr width;
      std::optional<InstancePortShape> portShape;
      if (connection.explicitSlice) {
        if (!connection.expr)
          continue;
        width = inferWidth(*connection.expr, scope);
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
        width =
            instancePortWidth(*port, instanceParams, constantCallEvaluator);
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
        // A multi-dimensional packed port keeps its per-dimension shape on
        // the connected net; the flat width is the product of its dimensions.
        portShape =
            instancePortShape(*port, instanceParams, constantCallEvaluator);
        if (portShape) {
          WidthExpr total = WidthExpr::constant(1);
          for (const auto& dimension : portShape->dims)
            total = WidthExpr::mul(std::move(total), dimension);
          width = std::move(total);
        }
      }
      else {
        continue;
      }
      if (width.isUnknown())
        continue;

      WidthConstraint constraint;
      constraint.targets.push_back(connection.netName);
      if (connection.explicitSlice) {
        constraint.sliceWidth = std::move(width);
      }
      else {
        constraint.fixed = std::move(width);
        if (portShape) {
          constraint.shape = std::move(portShape->dims);
          constraint.shapeText = std::move(portShape->text);
        }
      }
      constraint.source = "instance port '" + connection.portName + "'";
      constraint.scope = &scope;
      constraint.location = connection.location;
      result.push_back(std::move(constraint));
    }
  }
  return result;
}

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

namespace {

/// Removes all whitespace so type spellings that differ only in layout compare
/// equal.
std::string normalizeUnpackedTypeText(std::string_view text) {
  std::string result;
  result.reserve(text.size());
  for (char c : text) {
    if (!std::isspace(static_cast<unsigned char>(c)))
      result.push_back(c);
  }
  return result;
}

std::string unpackedTypeQualifiedName(std::string_view name,
                                      std::string_view package) {
  if (package.empty())
    return std::string(name);
  return std::string(package) + "::" + std::string(name);
}

/// Strips the internal `module:<owner>::` prefix used to make module-local type
/// identities nominal, so warnings keep showing the source spelling.
std::string unpackedTypeDisplayName(std::string_view name) {
  constexpr std::string_view prefix = "module:";
  if (name.starts_with(prefix)) {
    const size_t separator = name.find("::");
    if (separator != std::string_view::npos)
      return std::string(name.substr(separator + 2));
  }
  return std::string(name);
}

/// Key used to deduplicate unpacked-type warnings across alias spelling, local
/// and package typedefs, inline declarations and interface signals.
std::string unpackedTypeWarningKey(std::string_view canonicalName,
                                   std::string_view canonicalPackage,
                                   std::string_view owner,
                                   std::string_view typeName,
                                   std::string_view typePackage,
                                   std::string_view typeText) {
  const auto keyFor = [&](std::string_view name, std::string_view package) {
    if (!package.empty())
      return unpackedTypeQualifiedName(name, package);
    // A module-local typedef already carries its owning module.
    if (name.starts_with("module:"))
      return std::string(name);
    if (!owner.empty())
      return "module:" + std::string(owner) + "::" + std::string(name);
    return std::string(name);
  };
  if (!canonicalName.empty())
    return keyFor(canonicalName, canonicalPackage);
  if (!typeName.empty())
    return keyFor(typeName, typePackage);
  return "inline:" + normalizeUnpackedTypeText(typeText);
}

/// One step of an lvalue/reference chain: a member field or a bit/part
/// select applied to the current value.
struct UnpackedChainStep {
  enum class Kind { Field, Select };
  Kind kind = Kind::Field;
  std::string field;
};

struct UnpackedChain {
  std::string root;
  std::vector<UnpackedChainStep> steps;
  bool valid = true;
};

bool appendUnpackedMemberPart(const NameSyntax& name, UnpackedChain& chain) {
  switch (name.kind) {
    case SyntaxKind::IdentifierName: {
      const std::string field(name.as<IdentifierNameSyntax>().identifier.valueText());
      if (field.empty())
        return false;
      chain.steps.push_back({UnpackedChainStep::Kind::Field, field});
      return true;
    }
    case SyntaxKind::IdentifierSelectName: {
      auto& selectName = name.as<IdentifierSelectNameSyntax>();
      const std::string field(selectName.identifier.valueText());
      if (field.empty())
        return false;
      chain.steps.push_back({UnpackedChainStep::Kind::Field, field});
      for (const auto* select : selectName.selectors) {
        if (select)
          chain.steps.push_back({UnpackedChainStep::Kind::Select, {}});
      }
      return true;
    }
    case SyntaxKind::ScopedName: {
      auto& scoped = name.as<ScopedNameSyntax>();
      if (scoped.separator.kind != slang::parsing::TokenKind::Dot)
        return false;
      if (!appendUnpackedMemberPart(*scoped.left, chain))
        return false;
      return appendUnpackedMemberPart(*scoped.right, chain);
    }
    default:
      return false;
  }
}

bool appendUnpackedNameBase(const NameSyntax& name, UnpackedChain& chain) {
  switch (name.kind) {
    case SyntaxKind::IdentifierName: {
      if (!chain.root.empty()) {
        chain.valid = false;
        return false;
      }
      chain.root = std::string(name.as<IdentifierNameSyntax>().identifier.valueText());
      return !chain.root.empty();
    }
    case SyntaxKind::IdentifierSelectName: {
      auto& selectName = name.as<IdentifierSelectNameSyntax>();
      if (!chain.root.empty()) {
        chain.valid = false;
        return false;
      }
      chain.root = std::string(selectName.identifier.valueText());
      if (chain.root.empty())
        return false;
      for (const auto* select : selectName.selectors) {
        if (select)
          chain.steps.push_back({UnpackedChainStep::Kind::Select, {}});
      }
      return true;
    }
    case SyntaxKind::ScopedName: {
      auto& scoped = name.as<ScopedNameSyntax>();
      if (scoped.separator.kind != slang::parsing::TokenKind::Dot)
        return false;
      if (!appendUnpackedNameBase(*scoped.left, chain))
        return false;
      return appendUnpackedMemberPart(*scoped.right, chain);
    }
    default:
      return false;
  }
}

/// Extracts the root name and the ordered field/select steps of a reference.
bool extractUnpackedChain(const ExpressionSyntax& expr, UnpackedChain& chain) {
  if (!chain.valid)
    return false;
  switch (expr.kind) {
    case SyntaxKind::IdentifierName:
    case SyntaxKind::IdentifierSelectName:
    case SyntaxKind::ScopedName:
      return appendUnpackedNameBase(expr.as<NameSyntax>(), chain);
    case SyntaxKind::MemberAccessExpression: {
      auto& access = expr.as<MemberAccessExpressionSyntax>();
      if (!extractUnpackedChain(*access.left, chain))
        return false;
      const std::string field(access.name.valueText());
      if (field.empty())
        return false;
      chain.steps.push_back({UnpackedChainStep::Kind::Field, field});
      return true;
    }
    case SyntaxKind::ElementSelectExpression: {
      auto& select = expr.as<ElementSelectExpressionSyntax>();
      if (!extractUnpackedChain(*select.left, chain))
        return false;
      chain.steps.push_back({UnpackedChainStep::Kind::Select, {}});
      return true;
    }
    case SyntaxKind::ParenthesizedExpression:
      return extractUnpackedChain(
          *expr.as<ParenthesizedExpressionSyntax>().expression, chain);
    default:
      return false;
  }
}

/// Type descriptor of one reference target during unpacked validation.
struct ValueType {
  bool typed = false;
  bool unpacked = false;
  IbTypeKind kind = IbTypeKind::Unknown;
  std::string typeName;
  std::string typePackage;
  std::string canonicalName;
  std::string canonicalPackage;
  std::vector<IbTypeMemberInfo> members;
  bool packedSelectorsOnUnpacked = false;
};

ValueType valueTypeFromDescriptor(const TypeDescriptor& descriptor) {
  ValueType value;
  value.typed = descriptor.isTyped;
  value.unpacked = descriptor.unpacked;
  value.kind = descriptor.kind;
  value.typeName = descriptor.typeName;
  value.typePackage = descriptor.typePackage;
  value.canonicalName = descriptor.canonicalName;
  value.canonicalPackage = descriptor.canonicalPackage;
  value.members = descriptor.members;
  value.packedSelectorsOnUnpacked = descriptor.packedSelectorsOnUnpacked;
  return value;
}

ValueType valueTypeFromTypeState(const TypeState& state) {
  ValueType value;
  value.typed = true;
  value.unpacked = state.unpacked;
  value.kind = state.typeKind;
  value.typeName = state.typeName;
  value.typePackage = state.typePackage;
  value.canonicalName = state.canonicalName;
  value.canonicalPackage = state.canonicalPackage;
  value.members = state.members;
  return value;
}

ValueType valueTypeFromInterfaceSignal(const IbInterfaceSignal& signal) {
  ValueType value;
  value.typed = signal.isTyped;
  value.unpacked = signal.unpacked;
  value.kind = signal.typeKind;
  value.typeName = signal.typeName;
  value.typePackage = signal.typePackage;
  value.canonicalName = signal.canonicalName;
  value.canonicalPackage = signal.canonicalPackage;
  value.members = signal.members;
  value.packedSelectorsOnUnpacked = signal.packedSelectorsOnUnpacked;
  return value;
}

bool sameUnpackedValueType(const ValueType& lhs, const ValueType& rhs) {
  if (!lhs.unpacked || !rhs.unpacked)
    return false;
  if (!lhs.canonicalName.empty() && !rhs.canonicalName.empty()) {
    if (lhs.canonicalName != rhs.canonicalName)
      return false;
    if (!lhs.canonicalPackage.empty() || !rhs.canonicalPackage.empty())
      return lhs.canonicalPackage == rhs.canonicalPackage;
    return true;
  }
  if (!lhs.typeName.empty() && !rhs.typeName.empty()) {
    if (lhs.typeName != rhs.typeName)
      return false;
    if (!lhs.typePackage.empty() || !rhs.typePackage.empty())
      return lhs.typePackage == rhs.typePackage;
    return true;
  }
  return false;
}

struct UnpackedValidationContext {
  const ModuleDB& db;
  const Scope& moduleScope;
  const TypeResult* types = nullptr;
  const InterfaceAccessContext* interfaces = nullptr;
  std::vector<Diagnostic>& diagnostics;
  std::set<std::string> reported;

  bool reportOnce(std::string key, Diagnostic diagnostic) {
    if (!reported.insert(std::move(key)).second)
      return false;
    diagnostics.push_back(std::move(diagnostic));
    return true;
  }

  void emitInvalidPackedDimensions(slang::SourceLocation location,
                                   std::string_view target) {
    const std::string key =
        "dims:" + std::to_string(location.valid() ? location.offset() : 0) + ":" +
        std::string(target);
    reportOnce(key, Diagnostic::error(
                        "mhdl::infer.unsupported-decl-width",
                        "type of '" + std::string(target) +
                            "' applies packed dimensions to an unpacked "
                            "struct/union type; an unpacked type has no packed "
                            "layout",
                        location));
  }

  void emitAssignmentError(const ExpressionSyntax& expr, std::string_view target,
                           bool selectMessage, slang::SourceLocation location) {
    const std::string key =
        "assign:" + std::to_string(location.valid() ? location.offset() : 0) +
        ":" + (selectMessage ? "s:" : "a:") + printCompact(expr) + ":" +
        std::string(target);
    const std::string message =
        selectMessage
            ? "unpacked struct/union '" + std::string(target) +
                  "' has no packed layout; packed select on an unpacked type is "
                  "not allowed"
            : "unpacked struct/union '" + std::string(target) +
                  "' has no packed layout; assign a value of the same unpacked "
                  "type or assign individual members instead";
    reportOnce(key,
               Diagnostic::error("mhdl::infer.unpacked-assignment", message,
                                 location));
  }
};

const DataTypeSyntax* findScopeDeclType(const Scope& scope, std::string_view name,
                                        size_t& unpackedDims, bool& found) {
  found = false;
  unpackedDims = 0;
  for (const Scope* current = &scope; current; current = current->parent()) {
    if (current->hasLocal(name)) {
      found = true;
      unpackedDims = current->localUnpackedDims(name);
      return current->localType(name);
    }
    if (current->hasSignal(name)) {
      found = true;
      unpackedDims = current->signalUnpackedDims(name);
      return current->signalType(name);
    }
  }
  return nullptr;
}

/// Fills a named member/reference layout from the local typedef table or the
/// module database when the metadata did not already carry it.
void fillNamedLayout(ValueType& value, UnpackedValidationContext& context) {
  if (!value.members.empty() || value.typeName.empty())
    return;
  const IbTypeInfo* info = nullptr;
  if (value.typePackage.empty())
    info = context.moduleScope.findLocalTypeInfo(value.typeName);
  if (!info) {
    if (const Scope::WidthLookup* lookup =
            context.moduleScope.widthLookup())
      info = lookup->findType(value.typeName, value.typePackage);
  }
  if (!info) {
    info = value.typePackage.empty() ? context.db.findType(value.typeName)
                                     : context.db.findType(value.typeName,
                                                           value.typePackage);
  }
  if (!info)
    return;
  if (value.canonicalName.empty()) {
    value.canonicalName = info->canonicalName;
    value.canonicalPackage = info->canonicalPackage;
  }
  value.members = info->members;
  if (info->packedSelectorsOnUnpacked && value.unpacked)
    value.packedSelectorsOnUnpacked = true;
}

struct ResolvedChainValue {
  bool chainValid = false;
  bool hasValue = false;
  bool selectError = false;
  bool invalidPackedDimensions = false;
  ValueType value;
  std::string displayPath;
};

/// Resolves one reference chain in the live lexical scope. Root unpacked
/// declarator dimensions are consumed by leading selects; any remaining select
/// on an unpacked value is a packed-style select error. Interface references
/// resolve through the interface definition signal table.
ResolvedChainValue resolveUnpackedChain(const UnpackedChain& chain, const Scope& scope,
                                        UnpackedValidationContext& context) {
  ResolvedChainValue result;
  result.chainValid = true;
  result.displayPath = chain.root;
  size_t storageDims = 0;
  size_t stepIndex = 0;
  ValueType value;
  bool current = false;
  bool atRoot = true;

  const InterfaceReference* interfaceRef =
      context.interfaces ? context.interfaces->find(chain.root) : nullptr;
  if (interfaceRef) {
    size_t pos = 0;
    // Leading selects index an interface array (`bus[0].sig`).
    while (pos < chain.steps.size() &&
           chain.steps[pos].kind == UnpackedChainStep::Kind::Select)
      ++pos;
    if (pos >= chain.steps.size() ||
        chain.steps[pos].kind != UnpackedChainStep::Kind::Field)
      return result;
    const IbInterfaceInfo* definition =
        context.interfaces->definition(interfaceRef->interfaceType);
    if (!definition || definition->signals.empty())
      return result;
    const IbInterfaceSignal* signal = nullptr;
    for (const auto& candidate : definition->signals) {
      if (candidate.name == chain.steps[pos].field) {
        signal = &candidate;
        break;
      }
    }
    if (!signal)
      return result;
    value = valueTypeFromInterfaceSignal(*signal);
    if (value.packedSelectorsOnUnpacked)
      result.invalidPackedDimensions = true;
    result.displayPath += "." + chain.steps[pos].field;
    current = true;
    stepIndex = pos + 1;
    atRoot = false;
  }
  else {
    bool found = false;
    const DataTypeSyntax* type =
        findScopeDeclType(scope, chain.root, storageDims, found);
    if (found) {
      if (!type)
        return result;
      TypeDescriptor descriptor = describeDeclaredType(*type, scope);
      value = valueTypeFromDescriptor(descriptor);
      current = descriptor.resolved;
      if (value.packedSelectorsOnUnpacked)
        result.invalidPackedDimensions = true;
    }
    else if (context.types) {
      auto typeIt = context.types->types.find(chain.root);
      if (typeIt == context.types->types.end() || !typeIt->second.isTyped)
        return result;
      value = valueTypeFromTypeState(typeIt->second);
      fillNamedLayout(value, context);
      current = true;
    }
    else {
      return result;
    }
    if (!current)
      return result;
    stepIndex = 0;
    atRoot = true;
  }

  for (; stepIndex < chain.steps.size(); ++stepIndex) {
    const UnpackedChainStep& step = chain.steps[stepIndex];
    if (step.kind == UnpackedChainStep::Kind::Select) {
      if (atRoot && storageDims > 0) {
        --storageDims;
        continue;
      }
      if (value.unpacked) {
        result.selectError = true;
        return result;
      }
      continue;
    }
    atRoot = false;
    fillNamedLayout(value, context);
    if (value.members.empty()) {
      result.hasValue = false;
      return result;
    }
    const IbTypeMemberInfo* member = nullptr;
    for (const auto& candidate : value.members) {
      if (candidate.name == step.field) {
        member = &candidate;
        break;
      }
    }
    if (!member) {
      result.hasValue = false;
      return result;
    }
    result.displayPath += "." + step.field;
    value.unpacked = member->unpacked;
    value.kind = member->typeKind;
    value.typeName = member->typeName;
    value.typePackage = member->typePackage;
    value.canonicalName = member->canonicalName;
    value.canonicalPackage = member->canonicalPackage;
    value.members = member->members;
    value.packedSelectorsOnUnpacked = false;
    fillNamedLayout(value, context);
  }

  if (value.packedSelectorsOnUnpacked)
    result.invalidPackedDimensions = true;
  result.value = std::move(value);
  result.hasValue = true;
  return result;
}

/// Validates one assignment of unpacked struct/union values: a whole-object
/// copy is allowed only between references of the same unpacked type; packed
/// selects, compound updates, inc/dec and packed-style right-hand sides are
/// fatal.
void validateUnpackedAssignment(const ExpressionSyntax& lhs, const ExpressionSyntax& rhs,
                                const Scope& scope, AssignmentKind kind,
                                UnpackedValidationContext& context) {
  UnpackedChain lhsChain;
  bool lhsParsed = extractUnpackedChain(lhs, lhsChain) && lhsChain.valid;
  ResolvedChainValue lhsResolved;
  if (lhsParsed)
    lhsResolved = resolveUnpackedChain(lhsChain, scope, context);

  UnpackedChain rhsChain;
  bool rhsParsed = extractUnpackedChain(rhs, rhsChain) && rhsChain.valid;
  ResolvedChainValue rhsResolved;
  if (rhsParsed)
    rhsResolved = resolveUnpackedChain(rhsChain, scope, context);

  if (lhsParsed && lhsResolved.invalidPackedDimensions) {
    context.emitInvalidPackedDimensions(lhs.getFirstToken().location(),
                                        lhsResolved.displayPath);
    return;
  }
  if (rhsParsed && rhsResolved.invalidPackedDimensions) {
    context.emitInvalidPackedDimensions(rhs.getFirstToken().location(),
                                        rhsResolved.displayPath);
    return;
  }

  bool anySelect = false;
  if (rhsParsed && rhsResolved.selectError) {
    context.emitAssignmentError(rhs, rhsResolved.displayPath, /*selectMessage*/ true,
                                rhs.getFirstToken().location());
    anySelect = true;
  }
  if (lhsParsed && lhsResolved.selectError) {
    context.emitAssignmentError(lhs, lhsResolved.displayPath, /*selectMessage*/ true,
                                lhs.getFirstToken().location());
    anySelect = true;
  }
  if (anySelect)
    return;

  const bool lhsUnpacked =
      lhsParsed && lhsResolved.hasValue && lhsResolved.value.unpacked;
  const bool rhsUnpacked =
      rhsParsed && rhsResolved.hasValue && rhsResolved.value.unpacked;

  if (lhsUnpacked) {
    if (kind == AssignmentKind::Compound || kind == AssignmentKind::Increment) {
      context.emitAssignmentError(lhs, lhsResolved.displayPath,
                                  /*selectMessage*/ false,
                                  lhs.getFirstToken().location());
      return;
    }
    if (!rhsUnpacked || !rhsParsed ||
        !sameUnpackedValueType(lhsResolved.value, rhsResolved.value)) {
      context.emitAssignmentError(lhs, lhsResolved.displayPath,
                                  /*selectMessage*/ false,
                                  lhs.getFirstToken().location());
    }
    return;
  }
  // A whole unpacked value cannot be assigned to a plain/packed target: there
  // is no packed layout to convert into.
  if (rhsUnpacked) {
    context.emitAssignmentError(rhs, rhsResolved.displayPath,
                                /*selectMessage*/ false,
                                rhs.getFirstToken().location());
  }
}

/// Validates a declaration initializer against the declared type: a packed
/// style initializer ('0, a pattern, a literal) on an unpacked type is fatal;
/// a same-unpacked-type reference copy stays allowed.
void validateUnpackedInitializer(const DataTypeSyntax* type, size_t unpackedDims,
                                 std::string_view name,
                                 const ExpressionSyntax& initializer, const Scope& scope,
                                 slang::SourceLocation location,
                                 UnpackedValidationContext& context) {
  if (!type)
    return;
  TypeDescriptor descriptor = describeDeclaredType(*type, scope);
  if (descriptor.packedSelectorsOnUnpacked) {
    context.emitInvalidPackedDimensions(location, name);
    return;
  }
  if (!descriptor.resolved || !descriptor.unpacked)
    return;
  ValueType target = valueTypeFromDescriptor(descriptor);

  UnpackedChain chain;
  ResolvedChainValue rhsResolved;
  const bool parsed = extractUnpackedChain(initializer, chain) && chain.valid;
  if (parsed)
    rhsResolved = resolveUnpackedChain(chain, scope, context);
  if (parsed && rhsResolved.invalidPackedDimensions) {
    context.emitInvalidPackedDimensions(initializer.getFirstToken().location(),
                                        rhsResolved.displayPath);
    return;
  }
  if (parsed && rhsResolved.selectError) {
    context.emitAssignmentError(initializer, rhsResolved.displayPath,
                                /*selectMessage*/ true,
                                initializer.getFirstToken().location());
    return;
  }
  if (parsed && rhsResolved.hasValue && rhsResolved.value.unpacked &&
      sameUnpackedValueType(target, rhsResolved.value))
    return;
  context.emitAssignmentError(initializer, name, /*selectMessage*/ false, location);
}

/// Validates a declaration's type syntax for packed dimensions/selectors
/// applied to an unpacked struct/union (invalid SystemVerilog).
void validateDeclaredType(const DataTypeSyntax& type, const Scope& scope,
                          std::string_view name, slang::SourceLocation location,
                          UnpackedValidationContext& context) {
  const TypeDescriptor descriptor = describeDeclaredType(type, scope);
  if (!descriptor.packedSelectorsOnUnpacked)
    return;
  context.emitInvalidPackedDimensions(location, name);
}

/// Validates declarations and assignments inside every branch of a generate
/// construct, including constructs that are emitted verbatim without local
/// inference. The generate tree is always built by the IR builder, so pure
/// SystemVerilog loops/branches still get unpacked-type restriction checks in
/// their lexical generate scope without changing width inference or lowering.
void validateGenerateNode(const GenerateNodeIR& node, const Scope& parentScope,
                          const ModuleDB& db,
                          UnpackedValidationContext& context,
                          const InterfaceAccessContext* interfaces,
                          const AssignmentCallback* onAssignment,
                          const InitializerCallback* onInitializer) {
  (void)db;
  for (const GenerateBranchIR& branch : node.branches) {
    auto scope = Scope::createGenerateScope(parentScope);
    if (!node.genvarName.empty())
      scope->addParam(node.genvarName, nullptr, nullptr);
    for (const ParamIR& param : branch.scope.params)
      scope->addParam(param.name, param.defaultValue, param.type, param.local);

    ModuleIR local;
    local.moduleScope = std::move(scope);
    Scope& branchScope = *local.moduleScope;

    const auto validateDeclarators =
        [&](const DataTypeSyntax* type, const auto& declarators) {
          for (auto* declarator : declarators) {
            if (!declarator)
              continue;
            const std::string name(declarator->name.valueText());
            if (name.empty())
              continue;
            const size_t dims = declarator->dimensions.size();
            if (type) {
              branchScope.addSignal(name, type, dims);
              validateDeclaredType(*type, branchScope, name,
                                   declarator->name.location(), context);
            }
            if (declarator->initializer && declarator->initializer->expr &&
                onInitializer) {
              (*onInitializer)(type, dims, name,
                               *declarator->initializer->expr, branchScope,
                               declarator->name.location());
            }
          }
        };

    for (const GenerateMemberIR& member : branch.scope.members) {
      if (member.node || !member.syntax)
        continue;
      const MemberSyntax& syntax = *member.syntax;
      switch (syntax.kind) {
        case SyntaxKind::DataDeclaration: {
          auto& decl = syntax.as<DataDeclarationSyntax>();
          validateDeclarators(decl.type, decl.declarators);
          break;
        }
        case SyntaxKind::NetDeclaration: {
          auto& decl = syntax.as<NetDeclarationSyntax>();
          validateDeclarators(decl.type, decl.declarators);
          break;
        }
        case SyntaxKind::ContinuousAssign: {
          BlockIR block;
          block.kind = BlockIR::Kind::ContinuousAssign;
          block.syntax = &syntax;
          block.order = member.index;
          local.blocks.push_back(std::move(block));
          break;
        }
        case SyntaxKind::AlwaysBlock:
        case SyntaxKind::AlwaysCombBlock:
        case SyntaxKind::AlwaysFFBlock:
        case SyntaxKind::AlwaysLatchBlock:
        case SyntaxKind::InitialBlock:
        case SyntaxKind::FinalBlock: {
          BlockIR block;
          block.kind =
              syntax.kind == SyntaxKind::InitialBlock
                  ? BlockIR::Kind::Initial
                  : (syntax.kind == SyntaxKind::FinalBlock ? BlockIR::Kind::Final
                                                           : BlockIR::Kind::Always);
          block.syntax = &syntax;
          block.order = member.index;
          auto& procedural = syntax.as<ProceduralBlockSyntax>();
          block.scope = createStatementScope(*procedural.statement, branchScope);
          if (!block.scope)
            block.scope = std::make_unique<Scope>(&branchScope);
          local.blocks.push_back(std::move(block));
          break;
        }
        case SyntaxKind::MetaHDLFFStatement: {
          BlockIR block;
          block.kind = BlockIR::Kind::FF;
          block.syntax = &syntax;
          block.order = member.index;
          local.blocks.push_back(std::move(block));
          break;
        }
        case SyntaxKind::MetaHDLFSMStatement:
        case SyntaxKind::MetaHDLFSMNCStatement: {
          BlockIR block;
          block.kind = BlockIR::Kind::FSM;
          block.syntax = &syntax;
          block.order = member.index;
          local.blocks.push_back(std::move(block));
          break;
        }
        case SyntaxKind::FunctionDeclaration:
        case SyntaxKind::TaskDeclaration: {
          auto& fn = syntax.as<FunctionDeclarationSyntax>();
          SubroutineIR subroutine;
          subroutine.kind = fn.kind == SyntaxKind::TaskDeclaration
                                ? SubroutineIR::Kind::Task
                                : SubroutineIR::Kind::Function;
          subroutine.name =
              std::string(fn.prototype->name->getFirstToken().valueText());
          subroutine.returnType = fn.prototype->returnType;
          subroutine.syntax = &fn;
          subroutine.scope = createSubroutineScope(fn, branchScope);
          if (subroutine.kind == SubroutineIR::Kind::Function &&
              !subroutine.name.empty()) {
            subroutine.scope->addLocal(subroutine.name, subroutine.returnType);
          }
          local.subroutines.push_back(std::move(subroutine));
          break;
        }
        default:
          break;
      }
    }

    NetGraph localGraph;
    collectNetGraph(local, {}, localGraph, onAssignment, nullptr, interfaces,
                    onInitializer);
    for (const auto& nested : branch.scope.nodes) {
      if (nested) {
        validateGenerateNode(*nested, branchScope, db, context, interfaces,
                             onAssignment, onInitializer);
      }
    }
  }
}

/// Rejects `import pkg::...;` statements whose package has not been parsed.
///
/// A package is known when it is declared in this compilation unit (including
/// an inline `include expansion), compiled earlier in this invocation
/// (`externalPackages`), or recorded in ModuleDB from a parsed SystemVerilog
/// input or lazily loaded dependency. Each unknown package is reported once
/// per compilation unit at its first import item's package token.
void validatePackageImports(const MetaHDLModuleSyntax& unit,
                            const PackageConstants* externalPackages,
                            const ModuleDB& db,
                            std::vector<Diagnostic>& diagnostics) {
  std::set<std::string> parsedPackages;
  for (const auto& [name, constants] : collectPackageConstants(unit)) {
    (void)constants;
    parsedPackages.insert(name);
  }
  if (externalPackages) {
    for (const auto& [name, constants] : *externalPackages) {
      (void)constants;
      parsedPackages.insert(name);
    }
  }

  std::set<std::string> reported;
  auto inspect = [&](auto&& self, const SyntaxNode& node) -> void {
    if (node.kind == SyntaxKind::PackageImportDeclaration) {
      const auto& declaration = node.as<PackageImportDeclarationSyntax>();
      for (const auto* item : declaration.items) {
        if (!item)
          continue;
        if (item->package.isMissing())
          continue;
        const std::string package(item->package.valueText());
        if (package.empty() || parsedPackages.contains(package) ||
            db.hasPackage(package) || !reported.insert(package).second)
          continue;
        diagnostics.push_back(Diagnostic::error(
            "mhdl::infer.unknown-package",
            "imported package '" + package +
                "' has not been parsed; explicitly `include the file that "
                "declares it or add that file to the command line",
            item->package.location()));
      }
      return;
    }
    for (uint32_t i = 0; i < node.getChildCount(); ++i) {
      if (const auto* child = node.childNode(i))
        self(self, *child);
    }
  };
  inspect(inspect, unit);
}

/// True when @a text mentions @a package as a qualified name, as printed by
/// printCompact (`pkg :: ...`). The name has to start an identifier, so a
/// package whose name is a suffix of another identifier is not matched.
bool referencesPackage(const std::string& text, const std::string& package) {
  const std::string qualified = package + " ::";
  for (size_t pos = text.find(qualified); pos != std::string::npos;
       pos = text.find(qualified, pos + 1)) {
    if (pos == 0)
      return true;
    const unsigned char before = static_cast<unsigned char>(text[pos - 1]);
    if (!(std::isalnum(before) || before == '_' || before == '$'))
      return true;
  }
  return false;
}

} // namespace

InferredModule inferModule(const MetaHDLModuleSyntax& unit, const std::string& moduleName,
                           const ModuleDB& db,
                           const PackageConstants* externalPackages,
                           const InferOptions& options,
                           const PackageDeclarations* externalPackageDeclarations,
                           const mhdlc::PackageTypes* externalPackageTypes,
                           const std::vector<std::string>* externalGlobalDeclarations,
                           const slang::SourceManager* sourceManager) {
  InferredModule result;
  result.ir = buildModuleIR(unit, moduleName, db);

  // buildModuleIR loads every referenced SV module first, so packages parsed
  // from lazily loaded dependencies satisfy the import check.
  validatePackageImports(unit, externalPackages, db, result.diagnostics);

  // Globally visible subroutines from earlier files' includes are placed in
  // the oracle preamble (before the synthesized module) so they cannot collide
  // with module-local signals or ports. Declarations already present in this
  // unit are emitted by the oracle body builders themselves and must not be
  // duplicated.
  std::vector<std::string> globalDeclarations;
  if (externalGlobalDeclarations) {
    std::set<std::string> unitDeclarations;
    for (auto* member : unit.members) {
      if (!member ||
          (member->kind != SyntaxKind::FunctionDeclaration &&
           member->kind != SyntaxKind::TaskDeclaration &&
           member->kind != SyntaxKind::TypedefDeclaration &&
           member->kind != SyntaxKind::PackageImportDeclaration))
        continue;
      unitDeclarations.insert(printCompact(*member));
    }
    std::set<std::string> seen;
    std::vector<std::string> keptImports;
    std::vector<std::string> keptDeclarations;
    for (const auto& declarationText : *externalGlobalDeclarations) {
      if (declarationText.empty() || !seen.insert(declarationText).second)
        continue;
      if (declarationText.rfind("import ", 0) == 0) {
        keptImports.push_back(declarationText);
        continue;
      }
      if (unitDeclarations.contains(declarationText))
        continue;
      keptDeclarations.push_back(declarationText);
    }
    // An import in this unit is emitted inside the oracle module body, where
    // it does not reach the compilation-unit preamble. Only a unit that
    // declares every global declaration itself can therefore skip the
    // preamble copy of its import.
    for (const auto& declarationText : keptImports) {
      if (!keptDeclarations.empty() || !unitDeclarations.contains(declarationText))
        globalDeclarations.push_back(declarationText);
    }
    for (const auto& declarationText : keptDeclarations)
      globalDeclarations.push_back(declarationText);
  }

  // Packages declared by earlier files are put into the oracle preambles so
  // that the unit's imports and `pkg::` names elaborate. A package that this
  // unit declares itself is emitted by the oracle body builders. Only the
  // packages the unit can reach are kept: a kept package's declarations may
  // themselves use other earlier packages, so the search repeats until no
  // package is added. Global declarations pulled in from earlier units' includes
  // participate in the scan: they are emitted in the preamble too, so any
  // package they reference must be declared ahead of them.
  PackageDeclarations externalDeclarations;
  if (externalPackageDeclarations) {
    std::set<std::string> needed;
    std::string pending = printCompact(unit);
    for (const auto& declarationText : globalDeclarations) {
      pending.push_back('\n');
      pending += declarationText;
    }
    while (!pending.empty()) {
      std::string next;
      for (const auto& entry : *externalPackageDeclarations) {
        if (needed.contains(entry.first))
          continue;
        if (!referencesPackage(pending, entry.first))
          continue;
        needed.insert(entry.first);
        next += entry.second;
        next.push_back('\n');
      }
      pending = std::move(next);
    }
    const PackageConstants unitPackages = collectPackageConstants(unit);
    for (const auto& entry : *externalPackageDeclarations)
      if (needed.contains(entry.first) && !unitPackages.contains(entry.first))
        externalDeclarations.push_back(entry);
  }

  // MetaHDL constructs inside a generate region that lowering cannot
  // synthesize must fail closed before any output is produced (I2). The walk
  // runs after generate inference (see below) so a constant `for` loop that
  // task A3 lowers reports no diagnostic, while `if`/`case`, symbolic loops,
  // rawcode/control statements and interface instances still do.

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

  // FSM state registers, state constants and state indices are created by the
  // compiler while lowering. Register them before the net graph so a user
  // reference to one (`ctrl_fsm_cs[_RUN_]`, `fsm_ns`) never turns into a port.
  registerFsmGeneratedSymbols(result.ir, result.fsms);

  // Parameter environment and width lookup are installed before any typed
  // declaration is resolved: module-body typedef dimensions fold through the
  // same parameter bindings as every other width expression. The declared
  // widths are filled after the instance/interface tables are complete.
  const ParamEnv moduleParams = moduleParamEnv(result.ir, externalPackages);
  // Constant function calls in defaults fold through the same slang oracle as
  // width expressions, in a temporary child scope that binds the evolving
  // constant environment. Both the oracle body (per concrete binding set) and
  // the evaluation result (per expression) are memoized so repeated width
  // fixed-point rounds do not re-parse or re-elaborate the same query.
  std::map<std::string, OracleBody> constantOracleBodies;
  std::map<std::string, std::optional<int64_t>> constantOracleCache;
  const ConstantCallEvaluator evaluateConstant =
      [&](const ExpressionSyntax& expr,
          const ParamEnv& values) -> std::optional<int64_t> {
    std::string envKey;
    for (const auto& [name, value] : values.values()) {
      if (!value.isConstant())
        continue;
      envKey += name;
      envKey.push_back('=');
      envKey += std::to_string(value.value);
      envKey.push_back(';');
    }
    auto bodyIt = constantOracleBodies.find(envKey);
    if (bodyIt == constantOracleBodies.end()) {
      bodyIt = constantOracleBodies
                   .emplace(envKey,
                            buildConstantOracleBody(unit, result.ir, values,
                                                    externalDeclarations,
                                                    globalDeclarations))
                   .first;
    }
    const std::string expressionText = printCompact(expr);
    const std::string cacheKey = envKey + "\n" + expressionText;
    if (const auto cached = constantOracleCache.find(cacheKey);
        cached != constantOracleCache.end())
      return cached->second;
    const ConstantValueResult evaluated = ConstantValueOracle::evaluate(
        bodyIt->second.preamble, bodyIt->second.body, expressionText);
    const std::optional<int64_t> outcome =
        evaluated.ok ? std::optional<int64_t>(evaluated.value) : std::nullopt;
    constantOracleCache.emplace(cacheKey, outcome);
    return outcome;
  };
  // Folded values of the same parameters, used only to compare widths: the
  // emitted ranges keep the symbolic spelling above. `moduleParamEnv` marks
  // localparams override-dependent with a token scan, which also catches
  // width-only queries such as `H = $bits(P)` for a typed parameter whose
  // width cannot change on override. Recompute value dependence from the
  // expression shape before using it for width joins.
  const ParamEnv constantValues =
      moduleConstantEnv(result.ir, moduleParams, evaluateConstant);
  ParamEnv moduleValues;
  for (const auto& [name, value] : constantValues.values())
    moduleValues.bind(name, value);
  for (const auto& [name, spelling] : constantValues.spellings())
    moduleValues.bindSpelling(name, spelling);
  std::map<std::string, const ParamIR*> paramByName;
  for (const auto& param : result.ir.params)
    paramByName.emplace(param.name, &param);
  std::set<std::string> valueDependent;
  for (const auto& param : result.ir.params) {
    if (!param.local && moduleParams.isOverridable(param.name)) {
      moduleValues.markOverridable(param.name);
      valueDependent.insert(param.name);
    }
  }
  bool dependencyChanged = true;
  while (dependencyChanged) {
    dependencyChanged = false;
    for (const auto& param : result.ir.params) {
      if (!param.local || !param.defaultValue ||
          valueDependent.contains(param.name))
        continue;
      if (expressionValueDependsOnOverride(*param.defaultValue, paramByName,
                                           valueDependent)) {
        valueDependent.insert(param.name);
        dependencyChanged = true;
      }
    }
  }
  for (const auto& param : result.ir.params) {
    if (param.local && valueDependent.contains(param.name))
      moduleValues.markOverrideDependent(param.name);
  }
  // Every generate-loop genvar is marked in the module-level environment as
  // well. The per-iteration genvar environments can be empty (a zero-trip
  // loop, or an iteration table cleared by the cap), so width joins need
  // module-level fallback metadata to fail closed instead of emitting a range
  // that names a genvar. A loop genvar that shadows a module parameter or
  // localparam keeps the parameter classification: module-scope uses of that
  // name are not genvar-bearing.
  const auto markGenerateGenvars =
      [&](auto&& self,
          const std::vector<std::unique_ptr<GenerateNodeIR>>& nodes) -> void {
    for (const auto& node : nodes) {
      if (!node)
        continue;
      if (!node->genvarName.empty() &&
          moduleValues.find(node->genvarName) == nullptr)
        moduleValues.markGenvar(node->genvarName);
      for (const auto& branch : node->branches)
        self(self, branch.scope.nodes);
    }
  };
  markGenerateGenvars(markGenerateGenvars, result.ir.generateNodes);

  // Imported package constants are constants, not implicit nets. Registering
  // them in the module scope makes name resolution classify `ONE` as a
  // parameter, so the net graph never invents an input port for it. Qualified
  // references (`pkg::ONE`) already never reach the net graph.
  //
  // They are registered as localparams: a package constant is fixed and must
  // keep folding in constant generate conditions and bounds. A module
  // parameter stays overridable and symbolic; with the local flag the
  // generate-scope lookup falls through to the folded ParamEnv value instead
  // of treating the name as symbolic.
  for (const auto& [name, value] : moduleParams.values()) {
    (void)value;
    if (!result.ir.moduleScope->hasParam(name))
      result.ir.moduleScope->addParam(name, nullptr, nullptr, /* local */ true);
  }

  // Phase A width table. Explicit declarations are fixed; implicit nets start
  // unresolved and are widened by assignments.
  std::map<std::string, WidthExpr> widths;
  std::set<std::string> explicitWidths;

  // Packed shapes inferred from select chains on undeclared nets. The width
  // lookup sees the map by reference, so filling it later is visible to every
  // later width query.
  std::map<std::string, std::vector<WidthExpr>> inferredShapes;
  std::map<std::string, std::string> inferredShapeTexts;

  // Package constants compiled before this file answer `pkg::W` references;
  // a package declared in this unit shadows an earlier definition. The lookup
  // is installed before the declaration widths are computed so a scoped
  // constant folds like an imported one; its scope is the whole width fixed
  // point.
  PackageConstants scopedPackageConstants =
      externalPackages ? *externalPackages : PackageConstants{};
  for (auto& [name, constants] : collectPackageConstants(*result.ir.syntax))
    scopedPackageConstants.insert_or_assign(std::move(name), std::move(constants));
  // Package typedefs stay package-keyed; SignalWidthLookup applies the unit's
  // import declarations when resolving unqualified names.
  PackageTypes packageTypes =
      externalPackageTypes ? *externalPackageTypes : PackageTypes{};
  for (auto& [name, types] : collectPackageTypes(unit))
    packageTypes.insert_or_assign(std::move(name), std::move(types));
  // Interface references are shared by the width engine and the net-graph
  // walk: `bus.req` is never a data net, and its member width comes from the
  // interface definition. The table is filled once the instance/port tables
  // below are complete; the lookups hold a pointer, not a copy.
  InterfaceAccessContext interfaceAccess;
  interfaceAccess.db = &db;
  interfaceAccess.diagnostics = &result.diagnostics;
  SignalWidthLookup lookup(
      widths, moduleParams, moduleValues, inferredShapes, db,
      scopedPackageConstants, packageTypes, unit, &interfaceAccess,
      evaluateConstant,
      [&](const ExpressionSyntax& expr) {
        return expressionValueDependsOnOverride(expr, paramByName,
                                                valueDependent);
      });
  result.ir.moduleScope->setWidthLookup(&lookup);

  // Surface standard system calls in parameter defaults that the constant
  // environment could not fold. moduleConstantEnv runs without diagnostics, so
  // re-evaluate only unresolved defaults that mention a system call; the width
  // evaluator deduplicates the warning per call site.
  for (const auto& param : result.ir.params) {
    if (!param.defaultValue)
      continue;
    if (const WidthExpr* value = moduleValues.find(param.name);
        value && value->isConstant())
      continue;
    if (printCompact(*param.defaultValue).find('$') == std::string::npos)
      continue;
    (void)evalConstant(*param.defaultValue, *result.ir.moduleScope,
                       result.diagnostics);
  }

  UnpackedValidationContext unpackedValidation{
      db, *result.ir.moduleScope, nullptr, &interfaceAccess,
      result.diagnostics, {}};

  // Module-body typedefs: resolve the local type table and fold its metadata
  // into the declarations that name a local type. A local definition shadows an
  // IB typedef with the same name; a definition that cannot be represented is
  // reported by resolveLocalTypedefs and never falls back to a guessed width.
  // An imported package typedef is resolved only through the import-aware
  // lookup, so unimported package types stay unknown.
  resolveLocalTypedefs(*result.ir.moduleScope, result.diagnostics);
  for (auto& decl : result.ir.decls) {
    if (!decl.isTyped || decl.typeResolved || decl.typeName.empty())
      continue;
    const IbTypeInfo* info = nullptr;
    if (decl.typePackage.empty())
      info = result.ir.moduleScope->findLocalTypeInfo(decl.typeName);
    if (!info)
      info = lookup.findType(decl.typeName, decl.typePackage);
    if (!info)
      continue;
    decl.typeResolved = true;
    decl.typeKind = info->kind;
    decl.typeUnpacked = info->unpacked;
    decl.typeCanonicalName =
        info->canonicalName.empty() ? info->name : info->canonicalName;
    decl.typeCanonicalPackage = info->canonicalPackage;
    decl.typePackedSelectorsOnUnpacked = info->packedSelectorsOnUnpacked;
    decl.typeWidthExpr = info->widthExpr;
    decl.typeWidthUnknown = info->widthUnknown;
    if (!info->package.empty())
      decl.typePackage = info->package;
  }

  // Fail closed on a declaration type that applies packed dimensions or
  // selectors to an unpacked struct/union (`input alias_t [3:0] x;` or
  // `struct { ... } [3:0]`): the width follows packed rules but there is no
  // packed layout, so no valid declaration can be emitted.
  for (const auto& decl : result.ir.decls) {
    if (decl.type)
      validateDeclaredType(*decl.type, *result.ir.moduleScope, decl.name,
                           decl.location, unpackedValidation);
  }

  const std::vector<ResolvedInstance> instances =
      resolveInstances(result.ir, db, result.diagnostics, sourceManager);

  // An IB port type that itself recorded packed selectors on an unpacked type
  // (from `resolveNamedType` in the IP parser) fails closed when instantiated.
  {
    std::set<std::string> reportedInvalidPorts;
    for (const auto& resolved : instances) {
      if (!resolved.interface)
        continue;
      for (const auto& connection : resolved.connections) {
        const mhdlc::PortInfo* port = nullptr;
        for (const auto& candidate : resolved.interface->ports) {
          if (candidate.name == connection.portName) {
            port = &candidate;
            break;
          }
        }
        if (!port || !port->packedSelectorsOnUnpacked)
          continue;
        const std::string key =
            resolved.interface->name + "::" + connection.portName;
        if (!reportedInvalidPorts.insert(key).second)
          continue;
        slang::SourceLocation location = connection.location;
        if (connection.expr) {
          const slang::SourceLocation start =
              connection.expr->sourceRange().start();
          if (start.valid())
            location = start;
        }
        unpackedValidation.emitInvalidPackedDimensions(location,
                                                       connection.portName);
      }
    }
  }

  // Type awareness: typed instance ports constrain the nets they connect to,
  // and typed declarations seed the net type table.
  TypeResult typeResult = inferNetTypes(result.ir.decls, instances);
  appendDiagnostics(result.diagnostics, typeResult.diagnostics);
  unpackedValidation.types = &typeResult;

  // A named type ModuleDB cannot resolve has no width and cannot be emitted.
  // Inline struct/union/enum declarations are self-contained and never reach
  // this path. Module-body typedefs are defined by this module and were
  // resolved (or reported) above.
  std::set<std::string> reportedUnknownTypes;
  for (const auto& decl : result.ir.decls) {
    if (!decl.isTyped || decl.typeResolved || decl.typeName.empty())
      continue;
    if (result.ir.moduleScope->hasLocalTypedef(decl.typeName))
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
  std::vector<ParamEnv> instanceEnvs;
  instanceEnvs.reserve(instances.size());
  for (const auto& resolved : instances) {
    if (resolved.interface && resolved.instance) {
      instanceEnvs.push_back(buildInstanceEnv(
          *resolved.interface, *resolved.instance, moduleParams,
          result.diagnostics, evaluateConstant));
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
    // An interface instantiation flattened out of a bare generate region stays
    // inside that region (lowering prints it verbatim there); classifying it
    // at module scope would emit a second declaration. Record it separately
    // so Verilog-2001 lowering still rejects it, but keep its name/type
    // visible to interface resolution (sibling interface-port connections and
    // member accesses must see the local declaration) and out of
    // result.instances via interfaceInstanceIRs. No duplicate diagnostic is
    // emitted here: the generate region is its own lexical scope, so a
    // same-named module-level instance is not a conflict for this path.
    if (instance->inGenerate) {
      interfaceInstanceIRs.insert(instance);
      interfaceInstanceTypes.emplace(instance->instanceName,
                                     instance->moduleName);
      InferredInterfaceInstance interfaceInstance;
      interfaceInstance.interfaceName = instance->moduleName;
      interfaceInstance.instanceName = instance->instanceName;
      interfaceInstance.location = instance->location;
      interfaceInstance.syntax = instance->syntax;
      result.verbatimInterfaceInstances.push_back(std::move(interfaceInstance));
      continue;
    }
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
    interfaceInstance.declaration = instance->declaration;

    // Explicit unpacked dimensions on the interface instance declaration size
    // the instance array (e.g. `bus_if bus[CNT-1:0]();`). Fold them with the
    // enclosing module's parameter values, matching inferred enclosure ports.
    std::string instanceDimsText;
    if (instance->syntax && !instance->syntax->arrayDims.empty()) {
      instanceDimsText = dimensionListText(instance->syntax->arrayDims);
    }
    else if (instance->declaration &&
             instance->declaration->declarators.size() == 1 &&
             instance->declaration->declarators[0]) {
      instanceDimsText = dimensionListText(
          instance->declaration->declarators[0]->dimensions);
    }
    if (!instanceDimsText.empty()) {
      const std::string dimsText = portArrayDimExpr(instanceDimsText);
      if (dimsText.empty()) {
        result.diagnostics.push_back(Diagnostic::error(
            "mhdl::infer.interface-array-unresolved",
            "interface instance '" + interfaceInstance.instanceName +
                "' has an unpacked array dimension that cannot be reduced to a "
                "range",
            interfaceInstance.location));
      }
      else if (std::optional<std::string> folded =
                   interfaceArrayRange(dimsText, moduleValues)) {
        interfaceInstance.arrayRange = *folded;
        interfaceInstance.declaredArrayRange = dimsText;
      }
      else {
        result.diagnostics.push_back(Diagnostic::error(
            "mhdl::infer.interface-array-unresolved",
            "interface instance '" + interfaceInstance.instanceName +
                "' has the unpacked array dimension '" + dimsText +
                "', which does not fold to constants in the module parameter "
                "context",
            interfaceInstance.location));
      }
    }
    result.interfaceInstances.push_back(std::move(interfaceInstance));
  }

  // Array dimensions claimed by interface ports on the declared interface
  // instances. A single instance must agree with every use (Task 5).
  InterfaceArrayRegistry interfaceArrays(result.interfaceInstances);

  // Explicit interface ports declared in the .mhdl module body. They are real
  // module ports (not local instances), so connection actuals naming one pass
  // the port through to the child without inferring a duplicate enclosure port.
  // Fold their dimensions and validate their modport once here.
  std::map<std::string, InferredInterfacePortState> explicitInterfacePorts;
  for (const auto& decl : result.ir.decls) {
    if (!decl.isInterface || decl.inGenerate || decl.name.empty())
      continue;
    InferredInterfacePortState state;
    state.type = decl.typeText;
    state.modport = decl.modport;
    state.location = decl.location;
    const std::string dimsText = portArrayDimExpr(decl.unpackedDimsText);
    if (!decl.unpackedDimsText.empty()) {
      if (dimsText.empty()) {
        state.arrayUnknown = true;
        result.diagnostics.push_back(Diagnostic::error(
            "mhdl::infer.interface-array-unresolved",
            "interface port '" + decl.name +
                "' has an unpacked array dimension that cannot be reduced to a "
                "range",
            decl.location));
      }
      else if (std::optional<std::string> folded =
                   interfaceArrayRange(dimsText, moduleValues)) {
        state.arrayRange = *folded;
      }
      else {
        state.arrayUnknown = true;
        result.diagnostics.push_back(Diagnostic::error(
            "mhdl::infer.interface-array-unresolved",
            "interface port '" + decl.name + "' has the unpacked array dimension '" +
                dimsText + "', which does not fold to constants in the module "
                "parameter context",
            decl.location));
      }
    }
    if (!state.type.empty() && !state.modport.empty()) {
      const mhdlc::IbInterfaceInfo* definition = db.findInterface(state.type);
      if (!definition) {
        const_cast<mhdlc::ModuleDB&>(db).find(state.type);
        definition = db.findInterface(state.type);
      }
      if (!definition) {
        result.diagnostics.push_back(Diagnostic::error(
            "mhdl::infer.interface-definition-not-found",
            "interface port '" + decl.name + "' declares interface '" +
                state.type + "' with modport '" + state.modport +
                "', but no interface definition was found",
            decl.location));
      }
      else if (!interfaceHasModport(*definition, state.modport)) {
        state.modportInvalid = true;
        result.diagnostics.push_back(Diagnostic::error(
            "mhdl::infer.modport-mismatch",
            "interface port '" + decl.name + "' declares modport '" +
                state.modport + "' which interface '" + state.type +
                "' does not define",
            decl.location));
      }
    }
    explicitInterfacePorts.emplace(decl.name, std::move(state));
  }

  // Constant index evaluator for module-level interface array element
  // connections; parameter values come from the folded module environment.
  const InterfaceIndexEvaluator moduleIndexEvaluator =
      [&](const SelectorSyntax& selector) -> std::optional<std::vector<int64_t>> {
    if (selector.kind != SyntaxKind::BitSelect)
      return std::nullopt;
    const auto& bit = selector.as<BitSelectSyntax>();
    if (!bit.expr)
      return std::nullopt;
    const std::optional<int64_t> value = evaluateInterfaceIndexConstant(
        *bit.expr, *result.ir.moduleScope, moduleValues);
    if (!value)
      return std::nullopt;
    return std::vector<int64_t>{*value};
  };

  // Retain the resolved connections for W4 lowering: instance rules and
  // parameter substitution must not be re-derived there (Task 30). Interface
  // instances are excluded here; lowering prints them from
  // @c interfaceInstances instead.
  std::map<std::string, InferredInterfacePortState> inferredInterfacePorts;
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
                                  interfaceInstanceTypes, explicitInterfacePorts,
                                  instanceEnvs[instanceIndex], interfaceArrays,
                                  *result.ir.moduleScope, inferredInterfacePorts,
                                  db, result.diagnostics, &moduleIndexEvaluator);
    }
    result.instances.push_back(std::move(instance));
  }

  // Interface member accesses resolve through the declared instances and the
  // enclosure ports inferred above. The table is shared with the width engine
  // (installed before it) and with the net-graph walk below.
  for (const auto& [name, type] : interfaceInstanceTypes)
    interfaceAccess.addInstance(name, type);
  for (const auto& [name, state] : explicitInterfacePorts)
    interfaceAccess.addPort(name, state.type, state.modport);
  for (const auto& [name, state] : inferredInterfacePorts)
    interfaceAccess.addPort(name, state.type, state.modport);

  // Phase A declaration widths, now that every declaration and local typedef
  // is known.
  std::vector<Diagnostic> widthDiagnostics;
  for (const auto& decl : result.ir.decls) {
    const WidthExpr width =
        declarationWidth(decl, *result.ir.moduleScope, widthDiagnostics);
    auto [it, inserted] = widths.emplace(decl.name, width);
    if (!inserted && it->second.isUnknown() && !width.isUnknown())
      it->second = width;
    if (declaresExplicitWidth(decl))
      explicitWidths.insert(decl.name);
  }

  // Declared packed levels of every width-locked signal, including nonport
  // ranges that live on the declaration itself. Select uses are checked
  // against them during the net-graph walk.
  std::map<std::string, std::vector<DeclaredDimension>> moduleDeclaredShapes;
  for (const auto& decl : result.ir.decls) {
    if (!explicitWidths.contains(decl.name))
      continue;
    if (auto shape = declaredSelectShapesOf(decl, *result.ir.moduleScope, widths,
                                            &moduleValues))
      moduleDeclaredShapes.emplace(decl.name, std::move(*shape));
  }

  // Imported package constants are constants in the module's parameter
  // environment. Fold them into the declared widths so width checks use their
  // numeric values; module parameters stay symbolic (they substitute to
  // themselves). The declared range text is produced later without this
  // lookup, so generated ranges keep their source spelling (`[AW - 1:0]`).
  for (auto& [name, width] : widths) {
    (void)name;
    width = moduleParams.substitute(width);
  }

  std::vector<WidthConstraint> constraints = instanceWidthConstraints(
      instances, instanceEnvs, *result.ir.moduleScope, result.diagnostics,
      evaluateConstant);
  const size_t instanceConstraintCount = constraints.size();

  // Packed shapes of undeclared select bases, merged incrementally as each
  // select/assignment use is visited.
  std::map<std::string, InferredShapeState> selectEvidence;
  // Undeclared signals whose width was selected by value with an
  // override-dependent candidate taking part.
  std::map<std::string, bool> valueSelectedJoins;
  const DeclaredBoundsContext declaredBounds{
      &moduleDeclaredShapes, &explicitWidths, &moduleValues,
      result.ir.moduleScope.get()};

  std::set<std::string> concatTargets;
  std::vector<std::unique_ptr<Scope>> constraintScopes;
  const AssignmentCallback recordConstraint =
      [&constraints, &selectEvidence, &concatTargets, &moduleValues,
       &widthDiagnostics, &interfaceAccess, &unpackedValidation,
       &constraintScopes, &result](const ExpressionSyntax& lhs,
                                   const ExpressionSyntax& rhs,
                                   const Scope& scope, AssignmentKind kind) {
        // Unpacked struct/union restrictions run while the lexical scope is
        // alive, so procedure locals, function/task arguments and generate
        // iteration scopes resolve exactly like module-level declarations.
        validateUnpackedAssignment(lhs, rhs, scope, kind, unpackedValidation);
        WidthConstraint constraint;
        constraint.rhs = &rhs;
        constraint.lhs = &lhs;
        constraint.scope = stableScopeOf(scope);
        for (const Scope* current = &scope; current && !current->isModuleScope();
             current = current->parent()) {
          for (const auto& name : current->localNames()) {
            WidthConstraint::LocalTypeRef local;
            local.type = current->localType(name);
            local.unpackedDims = current->localUnpackedDims(name);
            if (local.type)
              constraint.localTypes.try_emplace(name, local);
          }
        }
        constraint.concatTarget =
            lhs.kind == SyntaxKind::ConcatenationExpression ||
            lhs.kind == SyntaxKind::StreamingConcatenationExpression;
        collectLValueNames(lhs, scope, constraint.targets);
        // An interface member (`bus.req`) is not a net: writing it constrains
        // no module width. Mixed concatenation targets keep their data nets.
        constraint.targets.erase(
            std::remove_if(constraint.targets.begin(), constraint.targets.end(),
                           [&interfaceAccess](const std::string& name) {
                             return interfaceAccess.find(name) != nullptr;
                           }),
            constraint.targets.end());
        if (constraint.targets.empty())
          return;
        // The walker's procedure scopes are temporaries. Give the constraint a
        // persistent scope carrying the typed locals visible at the assignment
        // so the fixed point resolves local operands exactly like the live
        // lexical scope did. A generate iteration stays the parent: its signals
        // and genvar still resolve, and generate-local width solving (which
        // runs before the module fixed point) sees the copied locals too.
        if (!constraint.localTypes.empty()) {
          const Scope* parent =
              constraint.scope ? constraint.scope : result.ir.moduleScope.get();
          auto persistent = std::make_unique<Scope>(parent);
          for (const auto& [name, local] : constraint.localTypes)
            persistent->addLocal(name, local.type, local.unpackedDims);
          constraint.scope = persistent.get();
          constraintScopes.push_back(std::move(persistent));
        }
        if (constraint.concatTarget)
          concatTargets.insert(constraint.targets.begin(),
                               constraint.targets.end());
        // The lvalue's remaining packed shape is the required shape of the
        // selected RHS value (and the check for an explicit RHS declaration).
        const LhsSelection lhsSelection = declaredMdaSelection(lhs, scope);
        constraint.lhsSelectedShape = lhsSelection.shape;
        recordContextualShapeEvidence(lhsSelection, rhs, scope, selectEvidence,
                                      &moduleValues, widthDiagnostics);
        constraints.push_back(std::move(constraint));
      };

  std::set<std::string> declaredSelectBases;
  const SelectChainCallback recordSelectChain =
      [&selectEvidence, &declaredSelectBases, &declaredBounds, &widthDiagnostics](
          const ExpressionSyntax& expr, const Scope& scope) {
        collectSelectChainEvidence(expr, scope, selectEvidence,
                                   &declaredSelectBases, &declaredBounds,
                                   widthDiagnostics);
      };

  const InitializerCallback recordInitializer =
      [&unpackedValidation](const DataTypeSyntax* type, size_t unpackedDims,
                            std::string_view name, const ExpressionSyntax& initializer,
                            const Scope& scope, slang::SourceLocation location) {
        validateUnpackedInitializer(type, unpackedDims, name, initializer, scope,
                                    location, unpackedValidation);
      };

  NetGraph graph;
  collectNetGraph(result.ir, instances, graph, &recordConstraint,
                  &recordSelectChain, &interfaceAccess, &recordInitializer);
  appendDiagnostics(result.diagnostics, widthDiagnostics);

  // M2 A2: infer the active constant generate loops in their own scopes. Outer
  // net edges and outer-target width constraints merge into the module graph
  // and constraint list; local names stay in per-iteration tables. Must run
  // before implicit module nets are materialized so a net first seen inside a
  // generate iteration gets a module width entry. The iteration scopes stay
  // alive until the width fixed point below finishes, because generated
  // constraints evaluate their right-hand sides in those scopes.
  //
  // Interface inference shares the module-level state: a generated interface
  // connection either targets a declared interface instance or infers an
  // enclosure interface port, and a promoted connection net carries the child's
  // TypeState so its port keeps the typedef.
  std::vector<std::unique_ptr<GenerateIterationScope>> generateScopes;
  std::set<std::string> generateLocalNames;
  std::vector<const void*> generateProceduralSites;
  std::map<std::string, TypeState> promotedTypes;
  GenerateInferenceContext generateContext{
      result.ir,
      moduleParams,
      moduleValues,
      db,
      interfaceInstanceTypes,
      explicitInterfacePorts,
      interfaceArrays,
      *result.ir.moduleScope,
      inferredInterfacePorts,
      interfaceAccess,
      promotedTypes,
      graph,
      constraints,
      &recordConstraint,
      &recordSelectChain,
      &recordInitializer,
      generateScopes,
      generateLocalNames,
      generateProceduralSites,
      result.diagnostics,
      evaluateConstant,
      sourceManager};
  result.generates = inferGenerateLoops(result.ir, generateContext);
  interfaceArrays.validate(result.diagnostics);

  // Generate bodies that are emitted verbatim are not walked by inference, so
  // their assignments would otherwise bypass unpacked-type validation. Walk
  // every generate branch in its lexical scope with a validation-only callback
  // (no width constraints are added for pass-through constructs).
  {
    const AssignmentCallback validateUnpackedOnly =
        [&unpackedValidation](const ExpressionSyntax& lhs,
                              const ExpressionSyntax& rhs, const Scope& scope,
                              AssignmentKind kind) {
          validateUnpackedAssignment(lhs, rhs, scope, kind, unpackedValidation);
        };
    for (const auto& member : result.ir.body) {
      if (!member.node)
        continue;
      validateGenerateNode(*member.node, *result.ir.moduleScope, db,
                           unpackedValidation, &interfaceAccess,
                           &validateUnpackedOnly, &recordInitializer);
    }
  }

  // A promoted generate connection net is a module net: its type state must
  // follow it, otherwise the enclosure port would be flattened to a bit vector
  // and lose the package import. Only names that stayed module-level are
  // merged; a name that is still generate-local has no enclosure port. A
  // module-level declaration keeps its own type: the merge never overwrites,
  // and a generated different type is reported instead.
  for (const auto& [name, state] : generateContext.promotedTypes) {
    if (generateLocalNames.contains(name))
      continue;
    auto [it, inserted] = typeResult.types.emplace(name, state);
    if (!inserted && !identicalTypeState(it->second, state)) {
      result.diagnostics.push_back(Diagnostic::error(
          "mhdl::infer.type-conflict",
          "generate iterations promote net '" + name +
              "' with a type that conflicts with the module-level declaration",
          slang::SourceLocation()));
    }
  }

  // Unpacked struct/union types are supported with packed-rule width inference
  // but have no packed layout. Recommend converting to a packed type once per
  // underlying type across declarations, inline records, instance ports and
  // generated instances. Interface signal accesses already warned during the
  // body walk; their canonical keys seed the shared deduplication set.
  {
    std::set<std::string> warnedUnpackedTypes =
        interfaceAccess.warnedUnpackedSignals;
    auto warnNamed = [&](const std::string& qualified,
                         slang::SourceLocation location) {
      result.diagnostics.push_back(Diagnostic::warning(
          "mhdl::infer.unpacked-type",
          "unpacked struct/union type '" + qualified +
              "' is supported with packed-rule width inference; use a packed "
              "struct/union type instead",
          location));
    };
    auto warnInline = [&](slang::SourceLocation location) {
      result.diagnostics.push_back(Diagnostic::warning(
          "mhdl::infer.unpacked-type",
          "unpacked struct/union type is supported with packed-rule width "
          "inference; use a packed struct/union type instead",
          location));
    };
    // Inline records nested inside a named/inline record are separate unpacked
    // types. Warn once per canonical member path without repeating the warning
    // for every use of the outer type.
    const auto warnNestedInline =
        [&](const std::vector<IbTypeMemberInfo>& members,
            std::string_view owner, slang::SourceLocation location,
            auto&& self) -> void {
      for (const auto& member : members) {
        if (member.typeName.empty() && member.unpacked &&
            !member.canonicalName.empty()) {
          const std::string key = unpackedTypeWarningKey(
              member.canonicalName, member.canonicalPackage, owner,
              member.typeName, member.typePackage, {});
          if (warnedUnpackedTypes.insert(key).second)
            warnInline(location);
        }
        if (!member.members.empty())
          self(member.members, owner, location, self);
      }
    };
    if (result.ir.moduleScope) {
      for (const auto& declaration : result.ir.moduleScope->localTypedefs()) {
        if (const IbTypeInfo* info =
                result.ir.moduleScope->findLocalTypeInfo(declaration.name)) {
          if (!info->unpacked || info->packedSelectorsOnUnpacked)
            continue;
          const bool nominal =
              info->canonicalPackage == info->package &&
              (info->canonicalName == info->name ||
               (!moduleName.empty() &&
                info->canonicalName ==
                    "module:" + moduleName + "::" + info->name));
          if (nominal) {
            warnedUnpackedTypes.insert(unpackedTypeWarningKey(
                info->canonicalName, info->canonicalPackage, moduleName,
                info->name, info->package, {}));
            warnNestedInline(info->members, moduleName, declaration.location,
                             warnNestedInline);
          }
        }
      }
    }
    const auto warnDeclNestedInline = [&](const DeclIR& decl,
                                          slang::SourceLocation location) {
      if (!decl.typeName.empty()) {
        const IbTypeInfo* info = nullptr;
        if (decl.typePackage.empty() && result.ir.moduleScope)
          info = result.ir.moduleScope->findLocalTypeInfo(decl.typeName);
        if (!info) {
          info = decl.typePackage.empty()
                     ? db.findType(decl.typeName)
                     : db.findType(decl.typeName, decl.typePackage);
        }
        if (info) {
          warnNestedInline(info->members, moduleName, location,
                           warnNestedInline);
          return;
        }
      }
      if (decl.type && result.ir.moduleScope) {
        const TypeDescriptor descriptor =
            describeDeclaredType(*decl.type, *result.ir.moduleScope);
        warnNestedInline(descriptor.members, moduleName, location,
                         warnNestedInline);
      }
    };
    for (const auto& decl : result.ir.decls) {
      if (!decl.isTyped || !decl.typeUnpacked)
        continue;
      const slang::SourceLocation location =
          decl.type ? decl.type->sourceRange().start() : decl.location;
      warnDeclNestedInline(decl, location);
      const std::string key = unpackedTypeWarningKey(
          decl.typeCanonicalName, decl.typeCanonicalPackage, moduleName,
          decl.typeName, decl.typePackage, decl.typeText);
      if (!warnedUnpackedTypes.insert(key).second)
        continue;
      if (!decl.typeName.empty()) {
        const std::string label =
            decl.typeCanonicalName.empty()
                ? unpackedTypeQualifiedName(decl.typeName, decl.typePackage)
                : unpackedTypeQualifiedName(
                      unpackedTypeDisplayName(decl.typeCanonicalName),
                      decl.typeCanonicalPackage);
        warnNamed(label, location);
      }
      else {
        warnInline(location);
      }
    }
    auto warnPort = [&](const mhdlc::PortInfo& port,
                        const InstanceConnection& connection,
                        std::string_view owner) {
      if (!port.isTyped || !port.typeUnpacked)
        return;
      slang::SourceLocation location = connection.location;
      if (connection.expr) {
        const slang::SourceLocation start =
            connection.expr->sourceRange().start();
        if (start.valid())
          location = start;
      }
      warnNestedInline(port.members, owner, location, warnNestedInline);
      const std::string key = unpackedTypeWarningKey(
          port.typeCanonicalName, port.typeCanonicalPackage, owner,
          port.typeName, port.typePackage, port.typeText);
      if (!warnedUnpackedTypes.insert(key).second)
        return;
      if (!port.typeName.empty()) {
        const std::string label =
            port.typeCanonicalName.empty()
                ? unpackedTypeQualifiedName(port.typeName, port.typePackage)
                : unpackedTypeQualifiedName(
                      unpackedTypeDisplayName(port.typeCanonicalName),
                      port.typeCanonicalPackage);
        warnNamed(label, location);
      }
      else {
        warnInline(location);
      }
    };
    for (const auto& resolved : instances) {
      if (!resolved.interface)
        continue;
      for (const auto& connection : resolved.connections) {
        for (const auto& port : resolved.interface->ports) {
          if (port.name == connection.portName) {
            warnPort(port, connection, resolved.interface->name);
            break;
          }
        }
      }
    }
    for (const auto& entry : result.generates) {
      for (const auto& instance : entry.instances) {
        if (!instance.moduleFound)
          continue;
        const mhdlc::ModuleInterface* iface =
            const_cast<ModuleDB&>(db).find(instance.moduleName);
        if (!iface)
          continue;
        for (const auto& connection : instance.connections) {
          for (const auto& port : iface->ports) {
            if (port.name == connection.portName) {
              warnPort(port, connection, instance.moduleName);
              break;
            }
          }
        }
      }
    }
  }

  // Undeclared interface connections propagate upward: the enclosing module
  // exposes one interface port per inferred name, carrying the child's
  // interface type and (folded) array dimension. A bare actual also keeps the
  // child's formal modport; an explicit modport selection leaves the inferred
  // port unqualified. An upper level can connect the port explicitly or leave
  // it undeclared and propagate it further, exactly like an input/output net.
  // This runs after generate inference so ports inferred inside an active
  // iteration are materialized too; the shared map keeps every name in one
  // place and materializes it once.
  for (const auto& [name, state] : inferredInterfacePorts) {
    if (graph.find(name) != nullptr) {
      // One identifier cannot be both an inferred interface port and a data
      // net: the generated module would declare two ports under the same name.
      result.diagnostics.push_back(Diagnostic::error(
          "mhdl::infer.interface-port-conflict",
          "interface port '" + name +
              "' is also used as a signal; an inferred interface connection "
              "name must not carry data connections",
          state.location));
      continue;
    }
    InferredPort port;
    port.name = name;
    port.info.name = name;
    port.info.dir = mhdlc::PortDir::Interface;
    port.info.typeText = state.type;
    port.info.typeName = state.type;
    port.info.modport = state.modport;
    port.info.arrayDimExpr = state.arrayRange;
    result.iface.ports.push_back(port.info);
    result.ports.push_back(std::move(port));
  }

  // A generate-local net has no module-level storage: referencing it from
  // outside its block would silently create an unrelated implicit net (or
  // leave the generated declaration undriven). Only explicitly module-level
  // names may cross the boundary.
  for (const auto& name : generateLocalNames) {
    if (result.ir.moduleScope->resolve(name) != NameClass::Unknown)
      continue;
    const NetGraph::Node* node = graph.find(name);
    if (!node)
      continue;
    slang::SourceLocation location;
    if (!node->drivers.empty())
      location = node->drivers.front();
    else if (!node->sinks.empty())
      location = node->sinks.front();
    result.diagnostics.push_back(Diagnostic::error(
        "mhdl::infer.generate-cross-block-reference",
        "generated name '" + name +
            "' is referenced outside its generate block; declare it at module "
            "level or keep the reference inside the block",
        location));
  }

  // Fail closed on every active generate construct lowering will not
  // synthesize. Constant loops lowered by A3 are silent; `if`/`case`,
  // symbolic loops, rawcode/control members, subroutines and interface
  // instances inside an active loop keep their `generate-unsupported` error.
  appendDiagnostics(result.diagnostics, collectGenerateGaps(result.ir));

  for (const auto& [name, node] : graph.nodes()) {
    (void)node;
    widths.emplace(name, WidthExpr::unknown());
  }

  // Materialize the incrementally validated shapes of undeclared select bases
  // now that every implicit net is known. Their total width is fixed by the
  // merged evidence, not by assignment widening.
  std::set<std::string> selectWidthNames;
  for (const auto& [name, state] : selectEvidence) {
    if (!widths.contains(name))
      continue;
    bool unknownDimension = false;
    for (const auto& dim : state.dims)
      if (dim.width.containsUnknown()) {
        unknownDimension = true;
        break;
      }
    if (!state.failed && unknownDimension) {
      // A dimension that failed closed on an unknown (a genvar with no usable
      // iteration table) has no range spelling. Keep its total width so the
      // final width check reports `mhdl::infer.unresolved-width` instead of a
      // narrowed range.
      WidthExpr total = WidthExpr::constant(1);
      for (const auto& dim : state.dims)
        total = WidthExpr::mul(std::move(total), dim.width);
      widths[name] = std::move(total);
      continue;
    }
    std::vector<WidthExpr> shape;
    std::string shapeRangeText;
    if (!buildInferredShape(state, name, shape, shapeRangeText, widthDiagnostics))
      continue;
    WidthExpr total = WidthExpr::constant(1);
    for (const auto& dimension : shape)
      total = WidthExpr::mul(std::move(total), dimension);
    // A single lower-bound dimension is only a minimum: a plain use may be
    // wider, so it must not become an authoritative exact shape. Lowering
    // spells the canonical range from the final width instead.
    const bool lowerBoundOnly = !state.exactLength && shape.size() == 1 &&
                                !state.dims.front().exact;
    // Select evidence on an implicit net is the assignment-lvalue width
    // evidence: whole-expression right-hand sides must not widen the net any
    // further. A rangeless declaration is only lower-bounded by its uses.
    if (!declaredSelectBases.contains(name))
      selectWidthNames.insert(name);
    widths[name] = std::move(total);
    if (lowerBoundOnly)
      continue;
    inferredShapes.emplace(name, std::move(shape));
    inferredShapeTexts.emplace(name, std::move(shapeRangeText));
  }

  // An instance connection to a multi-dimensional packed (MDA) port carries
  // the child port's per-dimension shape. An undeclared net with no select
  // evidence of its own keeps that structure for its declaration instead of
  // flattening to a vector of the same total width. Select evidence wins: it
  // is the structure the parent's own uses demand, and the Phase A conflict
  // checks compare it with the instance port width.
  for (const auto& constraint : constraints) {
    if (!constraint.shape)
      continue;
    for (const auto& name : constraint.targets) {
      auto widthIt = widths.find(name);
      if (widthIt == widths.end() || explicitWidths.contains(name) ||
          selectEvidence.contains(name) || inferredShapes.contains(name))
        continue;
      WidthExpr total = WidthExpr::constant(1);
      for (const auto& dimension : *constraint.shape)
        total = WidthExpr::mul(std::move(total), dimension);
      widthIt->second = std::move(total);
      inferredShapes.emplace(name, *constraint.shape);
      inferredShapeTexts.emplace(name, constraint.shapeText);
    }
  }

  // An MDA lvalue contributes the selected slice width to conflict checks.
  resolveConstraintLhsWidths(constraints, *result.ir.moduleScope, widthDiagnostics);
  appendDiagnostics(result.diagnostics, widthDiagnostics);

  // Width fixed point: assignments propagate RHS widths into undeclared nets.
  std::set<std::string> reportedConflicts;
  std::vector<Diagnostic> constraintDiagnostics;
  auto runPhaseA = [&]() {
    for (int round = 0; round < 16; ++round) {
      ++result.stats.phaseARounds;
      bool changed = false;
      constraintDiagnostics.clear();
      for (const auto& constraint : constraints) {
        // A generated iteration's local targets never enter the module width
        // table; skip those constraints instead of re-evaluating their RHS once
        // per round (the local fixed point already solved them).
        if (constraint.scope && constraint.scope->isGenerateScope()) {
          bool relevant = false;
          for (const auto& name : constraint.targets) {
            if (widths.contains(name)) {
              relevant = true;
              break;
            }
          }
          if (!relevant)
            continue;
        }
        const WidthExpr rhs = [&]() {
          if (constraint.fixed)
            return *constraint.fixed;
          if (constraint.sliceWidth)
            return *constraint.sliceWidth;
          // Generated iterations evaluate their right-hand sides in their own
          // scope; module-level constraints keep the module scope.
          const Scope& scope =
              constraint.scope ? *constraint.scope : *result.ir.moduleScope;
          // A plain assignment pattern takes its width from the assignment
          // target's declared type when that width is known.
          const WidthExpr* targetWidth = nullptr;
          WidthExpr targetValue;
          if (constraint.rhs->kind == SyntaxKind::AssignmentPatternExpression) {
            for (const auto& name : constraint.targets) {
              auto targetIt = widths.find(name);
              if (targetIt != widths.end() && !targetIt->second.isUnknown()) {
                targetValue = targetIt->second;
                targetWidth = &targetValue;
                break;
              }
            }
          }
          return inferAssignmentWidth(*constraint.rhs, scope,
                                      constraintDiagnostics, targetWidth);
        }();
        if (rhs.isUnknown())
          continue;
        // A concatenation lvalue sizes each operand on its own; the whole
        // right-hand side is not the width of any single target.
        if (constraint.concatTarget)
          continue;
        for (const auto& name : constraint.targets) {
          auto it = widths.find(name);
          if (it == widths.end())
            continue;
          const bool fixed =
              explicitWidths.contains(name) || inferredShapes.contains(name);
          if (fixed) {
            // An explicit slice selects part of the base net; the declared or
            // select-shape width of the base stays authoritative.
            if (constraint.sliceWidth)
              continue;
            // The selected LHS slice is the assignment's real width; a plain
            // identifier and single-dimension selects keep the whole width.
            WidthExpr limit = it->second;
            if (constraint.lhsWidth)
              limit = *constraint.lhsWidth;
            if (limit.isConstant() && rhs.isConstant() &&
                rhs.value > limit.value &&
                reportedConflicts.insert(name).second) {
              const DeclIR* decl = directionDecl(result.ir, name);
              const std::string source =
                  constraint.source.empty() ? "an assignment" : constraint.source;
              const std::string message =
                  "explicit width of '" + name + "' is " +
                  std::to_string(limit.value) + " bit(s) but " + source +
                  " needs " + std::to_string(rhs.value) + " bit(s)";
              const slang::SourceLocation location =
                  constraint.location.valid()
                      ? constraint.location
                      : (decl ? decl->location : slang::SourceLocation());
              // Instance port widths are authoritative and must match; an
              // ordinary assignment is context-determined and only warns, as
              // the legacy compiler does.
              const bool instanceSource = constraint.fixed.has_value();
              Diagnostic diagnostic =
                  instanceSource
                      ? Diagnostic::error("mhdl::infer.width-conflict", message,
                                          location)
                      : Diagnostic::warning("mhdl::infer.width-conflict", message,
                                            location);
              // The conflict is reported on the declaration but triggered by
              // the assignment: exit-style EVARs apply at the assignment.
              if (constraint.lhs)
                diagnostic.controlLocation = constraint.lhs->getFirstToken().location();
              result.diagnostics.push_back(std::move(diagnostic));
            }
            continue;
          }
          // A select chain (including an assignment lvalue) already defines
          // this net's width. A whole-expression right-hand side is context
          // and must not widen it, matching the legacy compiler.
          if (selectWidthNames.contains(name) && !constraint.fixed &&
              !constraint.sliceWidth)
            continue;
          const std::vector<ParamEnv>* genvarEnvs = nullptr;
          if (constraint.scope && constraint.scope->widthLookup())
            genvarEnvs =
                constraint.scope->widthLookup()->findGenvarEnvironments();
          bool selectedByValue = false;
          WidthExpr joined = joinWidth(it->second, rhs, &moduleValues, genvarEnvs,
                                       &selectedByValue);
          if (selectedByValue)
            valueSelectedJoins[name] = true;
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
  //
  // A chained select after a part-select is rejected by slang itself
  // (SelectAfterRangeSelect), and inference has already reported the precise
  // diagnostic. Querying the oracle would only add the generic oracle-failed
  // warning on top, so Phase B is skipped for that input.
  const bool illegalMdaSelect =
      std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
                  [](const Diagnostic& diagnostic) {
                    return diagnostic.code ==
                           "mhdl::infer.select-after-range-select";
                  });
  std::set<std::string> oracleInterfaceNames;
  for (const auto& [name, type] : interfaceInstanceTypes) {
    (void)type;
    oracleInterfaceNames.insert(name);
  }
  for (const auto& [name, state] : explicitInterfacePorts) {
    (void)state;
    oracleInterfaceNames.insert(name);
  }
  for (const auto& [name, state] : inferredInterfacePorts) {
    (void)state;
    oracleInterfaceNames.insert(name);
  }
  const OracleBody oracleBody =
      buildOracleBody(unit, result.ir, oracleInterfaceNames, externalDeclarations,
                      globalDeclarations);
  for (int round = 0; round < 8 && hasUnknownWidth() && !illegalMdaSelect; ++round) {
    const std::vector<TentativeDecl> tentative = tentativeDeclarations(
        widths, explicitWidths, graph, inferredShapeTexts);
    if (tentative.empty())
      break;
    const OracleResult oracleResult =
        TypeOracle().query(oracleBody.body, tentative, oracleBody.preamble);
    ++result.stats.oracleRounds;
    if (!oracleResult.ok) {
      result.stats.oracleFailed = true;
      result.diagnostics.push_back(Diagnostic::warning(
          "mhdl::infer.oracle-failed",
          "slang type oracle failed: " + oracleResult.error +
              (oracleResult.context.empty()
                   ? std::string()
                   : "; near: " + oracleResult.context)));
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
      // A concatenation operand contributes its own width; the oracle would
      // size an implicit net by the whole assignment (legacy keeps one bit).
      if (concatTargets.contains(name))
        continue;
      if (explicitWidths.contains(name) || inferredShapes.contains(name)) {
        // Explicit declarations and inferred MDA shapes are authoritative;
        // Phase A reports conflicts.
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
      // Generated local nets are per iteration and never enter the module
      // width table; two iterations must not be compared with each other.
      if (!widths.contains(name))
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

  // Width-mismatch lint (`--no-warn-width-mismatch` disables it in compiler
  // mode): a context-determined assignment whose right-hand side is wider than
  // the left-hand side silently truncates the value. The legacy whole-net
  // `width-conflict` warning above stays unconditional; this check additionally
  // covers select-derived widths and narrower selected slices. The API default
  // is off so a pure Verilog design analysis can stay quiet; the driver turns
  // it on for compiler mode.
  if (options.warnWidthMismatch) {
    std::set<std::string> reportedMismatches;
    for (const auto& constraint : constraints) {
      if (!constraint.lhs || constraint.fixed || constraint.sliceWidth ||
          constraint.concatTarget)
        continue;
      // Generated iterations keep their own local width tables; their nets are
      // not part of the module-level analysis.
      if (constraint.scope && constraint.scope->isGenerateScope())
        continue;
      const Scope& scope =
          constraint.scope ? *constraint.scope : *result.ir.moduleScope;
      const WidthExpr rhs = inferAssignmentWidth(*constraint.rhs, scope);
      if (!rhs.isConstant())
        continue;
      const WidthExpr lhsBits = inferWidth(*constraint.lhs, scope);
      if (!lhsBits.isConstant() || rhs.value <= lhsBits.value)
        continue;
      for (const auto& name : constraint.targets) {
        if (!widths.contains(name) || reportedConflicts.contains(name) ||
            !reportedMismatches.insert(name).second)
          continue;
        // A select on an unpacked array addresses a whole element; the packed
        // select rule would mistake it for a one-bit slice. Procedure locals
        // have no module-level declaration to check, so they stay quiet too.
        if (scope.resolve(name) == NameClass::Local)
          continue;
        const DeclIR* decl = directionDecl(result.ir, name);
        if (decl && !decl->unpackedDimsText.empty())
          continue;
        const slang::SourceLocation location =
            constraint.location.valid()
                ? constraint.location
                : constraint.lhs->getFirstToken().location();
        // Spell the lvalue as written (`b[0]`, not `b`): the net name alone
        // hides which slice the assignment actually writes.
        slang::syntax::SyntaxPrinter lhsPrinter;
        lhsPrinter.printExcludingLeadingComments(*constraint.lhs);
        std::string lhsText = lhsPrinter.str();
        while (!lhsText.empty() &&
               std::isspace(static_cast<unsigned char>(lhsText.front())))
          lhsText.erase(lhsText.begin());
        while (!lhsText.empty() &&
               std::isspace(static_cast<unsigned char>(lhsText.back())))
          lhsText.pop_back();
        result.diagnostics.push_back(Diagnostic::warning(
            "mhdl::infer.width-mismatch",
            "right-hand side of the assignment to '" + lhsText + "' is " +
                std::to_string(rhs.value) +
                " bit(s) but the selected left-hand side is " +
                std::to_string(lhsBits.value) +
                " bit(s); the value is truncated",
            location));
      }
    }
  }

  result.ir.moduleScope->setWidthLookup(nullptr);
  // The fixed point is done: generated constraints are never evaluated again,
  // so detach the iteration lookups before their owning tables go away.
  for (auto& scope : generateScopes) {
    if (scope && scope->scope)
      scope->scope->setWidthLookup(nullptr);
  }

  // Fail closed on declarations whose type M1 cannot resolve. A silent 1-bit
  // fallback would emit a wrong or unparseable net (an unsupported packed
  // dimension, struct/named/enum declarations are retyped). Unresolved
  // expressions (a package constant imported from outside this compilation
  // unit, for example) are kept symbolic: the declared range text is preserved
  // and a warning asks the generated context to resolve it.
  std::set<std::string> reportedUnsupportedDecls;
  std::set<std::string> reportedUnresolvedDecls;
  for (const auto& decl : result.ir.decls) {
    if (decl.isInterface)
      continue;
    if (!decl.type) {
      // A ranged nonport carries its packed dimensions on the declaration
      // itself. Fail closed on a dimension form this engine cannot spell
      // instead of silently falling back to a scalar net.
      if (decl.kind != DeclIR::Kind::NonPort || !decl.packedDimensions ||
          decl.packedDimensions->empty())
        continue;
      const auto widthIt = widths.find(decl.name);
      if (widthIt == widths.end() || widthIt->second.isUnknown()) {
        if (!reportedUnsupportedDecls.insert(decl.name).second)
          continue;
        result.diagnostics.push_back(Diagnostic::error(
            "mhdl::infer.unsupported-decl-width",
            "declaration '" + decl.name +
                "' uses a packed dimension whose width cannot be inferred",
            decl.location));
        continue;
      }
      if (hasUnresolvedSymbol(widthIt->second, moduleParams) &&
          reportedUnresolvedDecls.insert(decl.name).second) {
        result.diagnostics.push_back(Diagnostic::warning(
            "mhdl::infer.unresolved-decl-width",
            "width of '" + decl.name +
                "' could not be resolved; the declared range text is preserved "
                "and must resolve in the generated context",
            decl.location));
      }
      continue;
    }
    if (isUnsupportedDeclType(*decl.type)) {
      if (!reportedUnsupportedDecls.insert(decl.name).second)
        continue;
      result.diagnostics.push_back(Diagnostic::error(
          "mhdl::infer.unsupported-decl-width",
          "declaration '" + decl.name +
              "' uses a packed dimension or keyword type whose width cannot be "
              "inferred",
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
      if (decl && !decl->isInterface &&
          (decl->type ||
           (decl->packedDimensions && !decl->packedDimensions->empty())))
        continue;
      // A typed net keeps an unknown numeric width: its type text is emitted
      // instead of a 1-bit vector (Task 3), so a silent 1-bit default would be
      // misleading.
      if (typeResult.types.contains(name))
        continue;
      width = WidthExpr::constant(1);
    }
  }

  // A select-derived net that finishes one bit wide still needs a packed
  // dimension so a select such as `b[0]` stays legal in strict tools such as
  // Verilator. Run after the width fixed point so instance/assignment widths
  // can still widen the net first.
  for (const auto& [name, state] : selectEvidence) {
    (void)state;
    if (inferredShapes.contains(name) || inferredShapeTexts.contains(name) ||
        declaredSelectBases.contains(name))
      continue;
    const auto widthIt = widths.find(name);
    if (widthIt == widths.end() || !widthIt->second.isConstant() ||
        widthIt->second.value != 1)
      continue;
    inferredShapeTexts.emplace(name, "0:0");
  }

  // A width with a remaining max or an unknown node has no SystemVerilog
  // range spelling: a max only stays when an operand has no numeric value. A
  // plain Unknown width is the ordinary unresolved-width state handled by
  // other diagnostics (typed declarations keep their type text), so only
  // report compound expressions here instead of emitting text such as
  // `? - 1:0` or `max(A, B) - 1:0`.
  for (const auto& [name, width] : widths) {
    if (width.isUnknown() ||
        (!width.containsUnknown() && !width.containsMax()))
      continue;
    const DeclIR* decl = directionDecl(result.ir, name);
    const NetGraph::Node* node = graph.find(name);
    result.diagnostics.push_back(Diagnostic::error(
        "mhdl::infer.unresolved-width",
        "net '" + name + "' has incompatible symbolic width candidates (" +
            width.toString() + "); no valid range can be emitted",
        signalLocation(decl, node)));
  }

  // A width selected among several candidates by their values under the
  // parameters in effect is reported once per signal: an override of a
  // parameter does not make the signal wider.
  std::set<std::string> valueSelectedWidths;
  for (const auto& [name, state] : selectEvidence)
    if (state.valueSelected)
      valueSelectedWidths.insert(name);
  for (const auto& [name, selected] : valueSelectedJoins)
    if (selected)
      valueSelectedWidths.insert(name);
  for (const std::string& name : valueSelectedWidths) {
    const auto it = widths.find(name);
    if (it == widths.end() || it->second.containsMax() ||
        it->second.containsUnknown() ||
        !referencesParam(it->second, moduleValues))
      continue;
    const DeclIR* decl = directionDecl(result.ir, name);
    const NetGraph::Node* node = graph.find(name);
    result.diagnostics.push_back(Diagnostic::warning(
        "mhdl::infer.parameterized-width-inferred",
        "signal '" + name + "' is inferred to parameterized " +
            it->second.toString() +
            " width, use explicit declaration if this result is not intended",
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
  // Generated ff/fsm/always blocks drive outer nets procedurally too.
  proceduralSites.insert(generateProceduralSites.begin(),
                         generateProceduralSites.end());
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

  // Declared range text preserves parameter spelling (`[W-1:0]`) but folds
  // constant function calls (`[log2floor(4)-1:0]` -> `1:0`) through the
  // module's oracle, so child port interfaces carry concrete usable ranges.
  FunctionOnlyLookup rangeLookup(&lookup);
  Scope rangeScope(result.ir.moduleScope.get());
  rangeScope.setWidthLookup(&rangeLookup);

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
    // A compiler-generated FSM symbol is not a user-visible signal: it only
    // appears in the signal table when user code actually references it (the
    // net graph then has a node), and lowering always prints its declaration
    // from the FSM construct.
    if (decl && decl->compilerGenerated && !node)
      continue;

    InferredSignal signal;
    signal.name = name;
    signal.direction = direction;
    signal.explicitDirection = decl && decl->hasExplicitDirection;
    signal.isInterface = decl && decl->isInterface;
    signal.hasInitializer = decl && decl->hasInitializer;
    signal.inGenerate = decl && decl->inGenerate;
    if (decl) {
      signal.declKind = decl->kind;
      signal.unpackedDimsText = decl->unpackedDimsText;
      signal.compilerGenerated = decl->compilerGenerated;
    }
    signal.location = signalLocation(decl, node);
    if (auto typeIt = typeResult.types.find(name); typeIt != typeResult.types.end()) {
      signal.isTyped = true;
      signal.typeName = typeIt->second.typeName;
      signal.typePackage = typeIt->second.typePackage;
      signal.typeText = typeIt->second.typeText;
      signal.typeKind = typeIt->second.typeKind;
      signal.typeUnpacked = typeIt->second.unpacked;
      signal.typeCanonicalName = typeIt->second.canonicalName;
      signal.typeCanonicalPackage = typeIt->second.canonicalPackage;
    }
    signal.widthExplicit = explicitWidths.contains(name);
    if (decl && decl->type && !decl->isInterface) {
      signal.declaredRangeText = declaredRangeText(*decl->type, rangeScope);
    }
    else if (decl && decl->packedDimensions &&
             !decl->packedDimensions->empty()) {
      // A ranged nonport declares its packed dimensions on the declaration
      // itself (`nonport [2:0] name;`), not on a data type.
      signal.declaredRangeText =
          declaredRangeText(*decl->packedDimensions, rangeScope);
    }
    else if (auto shape = inferredShapeTexts.find(name);
             shape != inferredShapeTexts.end()) {
      // An undeclared MDA select base has no declaration; emit the canonical
      // shape synthesized from its select chains (`[2:0][4:0]`).
      signal.declaredRangeText = shape->second;
    }
    auto widthIt = widths.find(name);
    if (widthIt != widths.end())
      signal.width = widthIt->second;
    if (node) {
      signal.drivers = locationList(node->drivers);
      signal.sinks = locationList(node->sinks);
    }
    signal.driverKind = classifyDrivers(node);
    // A typed internal signal driven through a net site (continuous assignment
    // or an instance output/inout) must be declared as a net; a typed signal
    // written only by procedural blocks stays a variable. A typed signal driven
    // both ways has no single valid storage form, so it keeps the existing
    // mixed-driver diagnostic instead of silently picking one.
    signal.typedNet =
        signal.isTyped && signal.direction == PortDir::NonPort &&
        signal.driverKind == DriverKind::Continuous;
    if (signal.isTyped && signal.direction == PortDir::NonPort &&
        signal.driverKind == DriverKind::Mixed) {
      result.diagnostics.push_back(Diagnostic::error(
          "mhdl::infer.mixed-driver",
          "typed signal '" + name +
              "' is driven both procedurally and continuously; it cannot be "
              "declared as a net or a variable",
          signal.location));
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
      port.info.typeUnpacked = signal.typeUnpacked;
      port.info.typeCanonicalName = signal.typeCanonicalName;
      port.info.typeCanonicalPackage = signal.typeCanonicalPackage;
      port.info.widthUnknown = signal.width.isUnknown();
    }
    else if (decl) {
      if (decl->isInterface) {
        port.info.modport = decl->modport;
        port.info.typeText = decl->typeText;
        port.info.typeName = decl->typeText;
      }
      else if (decl->type) {
        port.info.typeText = portTypeText(*decl->type);
      }
    }
    // Unpacked dimensions are storage shape: they stay after the port name and
    // never fold into widthExpr (the element width). Text that cannot be
    // preserved verbatim fails closed instead of being emitted as a scalar.
    if (!signal.unpackedDimsText.empty()) {
      port.info.arrayDimExpr = portArrayDimExpr(signal.unpackedDimsText);
      port.info.arrayDimUnknown = port.info.arrayDimExpr.empty();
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
