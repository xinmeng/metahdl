#include "mhdlc/infer/width.hh"

#include "mhdlc/infer/params.hh"

#include <algorithm>
#include <cctype>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include <utility>

namespace mhdlc::infer {
namespace {

using namespace slang;
using namespace slang::syntax;

constexpr int MaxEvalDepth = 32;

bool isAssignmentKind(SyntaxKind kind) {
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

bool isArithmeticKind(SyntaxKind kind) {
  switch (kind) {
    case SyntaxKind::AddExpression:
    case SyntaxKind::SubtractExpression:
    case SyntaxKind::MultiplyExpression:
    case SyntaxKind::DivideExpression:
    case SyntaxKind::PowerExpression:
    case SyntaxKind::ModExpression:
      return true;
    default:
      return false;
  }
}

bool isBitwiseKind(SyntaxKind kind) {
  switch (kind) {
    case SyntaxKind::BinaryAndExpression:
    case SyntaxKind::BinaryOrExpression:
    case SyntaxKind::BinaryXorExpression:
    case SyntaxKind::BinaryXnorExpression:
      return true;
    default:
      return false;
  }
}

bool isShiftKind(SyntaxKind kind) {
  switch (kind) {
    case SyntaxKind::LogicalShiftLeftExpression:
    case SyntaxKind::LogicalShiftRightExpression:
    case SyntaxKind::ArithmeticShiftLeftExpression:
    case SyntaxKind::ArithmeticShiftRightExpression:
      return true;
    default:
      return false;
  }
}

bool isComparisonOrLogicalKind(SyntaxKind kind) {
  switch (kind) {
    case SyntaxKind::EqualityExpression:
    case SyntaxKind::InequalityExpression:
    case SyntaxKind::CaseEqualityExpression:
    case SyntaxKind::CaseInequalityExpression:
    case SyntaxKind::WildcardEqualityExpression:
    case SyntaxKind::WildcardInequalityExpression:
    case SyntaxKind::LessThanExpression:
    case SyntaxKind::LessThanEqualExpression:
    case SyntaxKind::GreaterThanExpression:
    case SyntaxKind::GreaterThanEqualExpression:
    case SyntaxKind::LogicalAndExpression:
    case SyntaxKind::LogicalOrExpression:
    case SyntaxKind::LogicalImplicationExpression:
    case SyntaxKind::LogicalEquivalenceExpression:
      return true;
    default:
      return false;
  }
}

bool isFoldableCompareOrLogicalKind(SyntaxKind kind) {
  switch (kind) {
    case SyntaxKind::EqualityExpression:
    case SyntaxKind::InequalityExpression:
    case SyntaxKind::LessThanExpression:
    case SyntaxKind::LessThanEqualExpression:
    case SyntaxKind::GreaterThanExpression:
    case SyntaxKind::GreaterThanEqualExpression:
    case SyntaxKind::LogicalAndExpression:
    case SyntaxKind::LogicalOrExpression:
      return true;
    default:
      return false;
  }
}

std::optional<WidthExpr::Kind> valueBinaryKind(SyntaxKind kind) {
  switch (kind) {
    case SyntaxKind::AddExpression:
      return WidthExpr::Kind::Add;
    case SyntaxKind::SubtractExpression:
      return WidthExpr::Kind::Sub;
    case SyntaxKind::MultiplyExpression:
      return WidthExpr::Kind::Mul;
    case SyntaxKind::DivideExpression:
      return WidthExpr::Kind::Div;
    case SyntaxKind::ModExpression:
      return WidthExpr::Kind::Mod;
    case SyntaxKind::PowerExpression:
      return WidthExpr::Kind::Power;
    default:
      return std::nullopt;
  }
}

void addM2(std::vector<Diagnostic>* diagnostics, const SyntaxNode& node,
           std::string_view feature) {
  if (!diagnostics)
    return;
  diagnostics->push_back(Diagnostic::warning(
      "mhdl::infer.m2-unsupported",
      std::string(feature) + " requires M2 inference; M1 keeps it unresolved",
      node.getFirstToken().location()));
}

/// Reports an unresolved M2 construct with a construct-specific message.
void addM2Message(std::vector<Diagnostic>* diagnostics, const SyntaxNode& node,
                  std::string message) {
  if (!diagnostics)
    return;
  diagnostics->push_back(Diagnostic::warning(
      "mhdl::infer.m2-unsupported", std::move(message),
      node.getFirstToken().location()));
}

/// Reports a diagnostic with an explicit code and severity, deduplicating
/// identical diagnostics so fixed-point rounds do not repeat a message.
void addM2Message(std::vector<Diagnostic>* diagnostics, const SyntaxNode& node,
                  std::string message, std::string_view code,
                  Severity severity) {
  if (!diagnostics)
    return;
  Diagnostic diagnostic;
  diagnostic.severity = severity;
  diagnostic.code = std::string(code);
  diagnostic.message = std::move(message);
  diagnostic.location = node.getFirstToken().location();
  if (std::find(diagnostics->begin(), diagnostics->end(), diagnostic) ==
      diagnostics->end())
    diagnostics->push_back(std::move(diagnostic));
}

void addConstantCallWarning(std::vector<Diagnostic>* diagnostics,
                            const SyntaxNode& node, std::string_view name) {
  addM2Message(diagnostics, node,
               "cannot evaluate standard system call '" + std::string(name) +
                   "' in a constant expression",
               "mhdl::infer.constant-call-unevaluable", Severity::Warning);
}

/// Reports a packed-layout assumption on an unpacked type as a hard error:
/// the width follows the packed rules, but no packed layout exists for casts,
/// assignment patterns or bit selects.
void addUnpackedCastError(std::vector<Diagnostic>* diagnostics,
                          const SyntaxNode& node, std::string_view targetText) {
  if (!diagnostics)
    return;
  diagnostics->push_back(Diagnostic::error(
      "mhdl::infer.m2-unsupported",
      "cast to unpacked type '" + std::string(targetText) +
          "' has no packed layout; unpacked struct/union casts and assignment "
          "patterns are not supported",
      node.getFirstToken().location()));
}

std::optional<int64_t> parseDigits(std::string_view text, int base) {
  std::string digits;
  for (char c : text) {
    if (c == '_')
      continue;
    digits.push_back(c);
  }
  if (digits.empty())
    return std::nullopt;
  if (base == 10) {
    try {
      return std::stoll(digits);
    }
    catch (...) {
      return std::nullopt;
    }
  }
  int64_t value = 0;
  for (char c : digits) {
    int digit = 0;
    if (c >= '0' && c <= '9')
      digit = c - '0';
    else if (c >= 'a' && c <= 'f')
      digit = c - 'a' + 10;
    else if (c >= 'A' && c <= 'F')
      digit = c - 'A' + 10;
    else
      return std::nullopt; // x, z, ?
    if (digit >= base)
      return std::nullopt;
    if (value > (std::numeric_limits<int64_t>::max() - digit) / base)
      return std::nullopt;
    value = value * base + digit;
  }
  return value;
}

std::optional<int64_t> literalValue(const ExpressionSyntax& expr) {
  switch (expr.kind) {
    case SyntaxKind::IntegerLiteralExpression: {
      auto& literal = expr.as<LiteralExpressionSyntax>();
      return parseDigits(literal.literal.rawText(), 10);
    }
    case SyntaxKind::IntegerVectorExpression: {
      auto& literal = expr.as<IntegerVectorExpressionSyntax>();
      const std::string_view baseText = literal.base.rawText();
      if (baseText.empty())
        return std::nullopt;
      int base = 10;
      switch (std::tolower(static_cast<unsigned char>(baseText.back()))) {
        case 'b':
          base = 2;
          break;
        case 'o':
          base = 8;
          break;
        case 'd':
          base = 10;
          break;
        case 'h':
          base = 16;
          break;
        default:
          return std::nullopt;
      }
      return parseDigits(literal.value.rawText(), base);
    }
    case SyntaxKind::UnbasedUnsizedLiteralExpression: {
      const std::string_view text =
          expr.as<LiteralExpressionSyntax>().literal.rawText();
      if (text.find('1') != std::string_view::npos)
        return 1;
      return 0;
    }
    default:
      return std::nullopt;
  }
}

std::optional<int64_t> literalWidth(const ExpressionSyntax& expr) {
  switch (expr.kind) {
    case SyntaxKind::IntegerLiteralExpression:
      return 32;
    case SyntaxKind::IntegerVectorExpression: {
      auto& literal = expr.as<IntegerVectorExpressionSyntax>();
      if (!literal.size)
        return 32;
      return parseDigits(literal.size.rawText(), 10);
    }
    case SyntaxKind::UnbasedUnsizedLiteralExpression:
      return 1;
    default:
      return std::nullopt;
  }
}

/// Resolves the bit width of a unary reduction operand. Literals use their
/// spelling width; parameter identifiers use their declared type or default
/// declaration width. Returns nullopt when the width is not unambiguous so
/// callers fold to Unknown instead of guessing a 32-bit integer.
std::optional<int64_t> reductionOperandWidth(const ExpressionSyntax& expr,
                                             const Scope& scope,
                                             int depth = 0) {
  if (depth > MaxEvalDepth)
    return std::nullopt;
  if (auto width = literalWidth(expr))
    return width && *width > 0 ? width : std::nullopt;
  switch (expr.kind) {
    case SyntaxKind::ParenthesizedExpression:
      return reductionOperandWidth(
          *expr.as<ParenthesizedExpressionSyntax>().expression, scope, depth + 1);
    case SyntaxKind::UnaryPlusExpression:
    case SyntaxKind::UnaryMinusExpression:
    case SyntaxKind::UnaryBitwiseNotExpression:
      return reductionOperandWidth(
          *expr.as<PrefixUnaryExpressionSyntax>().operand, scope, depth + 1);
    case SyntaxKind::SignedCastExpression: {
      const auto& cast = expr.as<SignedCastExpressionSyntax>();
      if (cast.inner)
        return reductionOperandWidth(*cast.inner->expression, scope, depth + 1);
      return std::nullopt;
    }
    case SyntaxKind::ConditionalExpression: {
      const auto& conditional = expr.as<ConditionalExpressionSyntax>();
      const auto left =
          reductionOperandWidth(*conditional.left, scope, depth + 1);
      const auto right =
          reductionOperandWidth(*conditional.right, scope, depth + 1);
      if (!left || !right)
        return std::nullopt;
      return std::max(*left, *right);
    }
    case SyntaxKind::MinTypMaxExpression:
      return reductionOperandWidth(
          *expr.as<MinTypMaxExpressionSyntax>().typ, scope, depth + 1);
    case SyntaxKind::BadExpression:
      return reductionOperandWidth(*expr.as<BadExpressionSyntax>().expr, scope,
                                   depth + 1);
    case SyntaxKind::IdentifierName: {
      const std::string_view name =
          expr.as<IdentifierNameSyntax>().identifier.valueText();
      const Scope* owner = &scope;
      while (owner && !owner->hasParam(name))
        owner = owner->parent();
      if (!owner)
        return std::nullopt;
      if (const auto* type = owner->paramType(name)) {
        const bool defaultImplicit =
            type->kind == SyntaxKind::ImplicitType &&
            type->as<ImplicitTypeSyntax>().dimensions.empty() &&
            !type->as<ImplicitTypeSyntax>().signing;
        if (!defaultImplicit) {
          const WidthExpr declared = typeWidth(*type, scope, nullptr);
          if (const auto width = declared.constantValue())
            return *width > 0 ? width : std::nullopt;
          return std::nullopt;
        }
      }
      if (const auto* defaultValue = owner->paramDefault(name))
        return reductionOperandWidth(*defaultValue, scope, depth + 1);
      return std::nullopt;
    }
    default:
      break;
  }
  if (BinaryExpressionSyntax::isKind(expr.kind)) {
    const auto& binary = expr.as<BinaryExpressionSyntax>();
    if (isAssignmentKind(expr.kind))
      return reductionOperandWidth(*binary.right, scope, depth + 1);
    if (isArithmeticKind(expr.kind) || isBitwiseKind(expr.kind)) {
      const auto left =
          reductionOperandWidth(*binary.left, scope, depth + 1);
      const auto right =
          reductionOperandWidth(*binary.right, scope, depth + 1);
      if (!left || !right)
        return std::nullopt;
      return std::max(*left, *right);
    }
    if (isShiftKind(expr.kind))
      return reductionOperandWidth(*binary.left, scope, depth + 1);
    if (isComparisonOrLogicalKind(expr.kind))
      return 1;
  }
  return std::nullopt;
}

bool oddParity(uint64_t bits) {
  bool parity = false;
  while (bits != 0) {
    parity = !parity;
    bits &= bits - 1;
  }
  return parity;
}

/// True when @a expr derives its width solely from unsized decimal or unsized
/// based literals (possibly through context-determined operators and unary
/// sign/bitwise operators). Such an expression still has the legacy 32-bit
/// width on its own, but its width is context-determined when paired with a
/// non-literal operand in an assignment.
bool isUnsizedLiteralWidth(const ExpressionSyntax& expr) {
  switch (expr.kind) {
    case SyntaxKind::IntegerLiteralExpression:
      return true;
    case SyntaxKind::IntegerVectorExpression:
      return !expr.as<IntegerVectorExpressionSyntax>().size;
    case SyntaxKind::ParenthesizedExpression:
      return isUnsizedLiteralWidth(
          *expr.as<ParenthesizedExpressionSyntax>().expression);
    case SyntaxKind::UnaryPlusExpression:
    case SyntaxKind::UnaryMinusExpression:
    case SyntaxKind::UnaryBitwiseNotExpression:
      return isUnsizedLiteralWidth(
          *expr.as<PrefixUnaryExpressionSyntax>().operand);
    case SyntaxKind::SignedCastExpression: {
      const auto& cast = expr.as<SignedCastExpressionSyntax>();
      return cast.inner && isUnsizedLiteralWidth(*cast.inner->expression);
    }
    case SyntaxKind::ConditionalExpression: {
      const auto& conditional = expr.as<ConditionalExpressionSyntax>();
      return isUnsizedLiteralWidth(*conditional.left) &&
             isUnsizedLiteralWidth(*conditional.right);
    }
    case SyntaxKind::MinTypMaxExpression:
      return isUnsizedLiteralWidth(
          *expr.as<MinTypMaxExpressionSyntax>().typ);
    case SyntaxKind::BadExpression:
      return isUnsizedLiteralWidth(*expr.as<BadExpressionSyntax>().expr);
    default:
      break;
  }
  if (BinaryExpressionSyntax::isKind(expr.kind)) {
    const auto& binary = expr.as<BinaryExpressionSyntax>();
    if (isArithmeticKind(expr.kind) || isBitwiseKind(expr.kind)) {
      return isUnsizedLiteralWidth(*binary.left) &&
             isUnsizedLiteralWidth(*binary.right);
    }
    if (isShiftKind(expr.kind))
      return isUnsizedLiteralWidth(*binary.left);
  }
  return false;
}

int64_t clog2Value(int64_t value) {
  // Legacy mhdlc: $clog2(0) == 1, $clog2(1) == 0, otherwise ceil(log2(v)).
  if (value <= 0)
    return 1;
  int64_t bits = 0;
  int64_t power = 1;
  while (power < value && bits < 63) {
    power <<= 1;
    ++bits;
  }
  return bits;
}

std::string_view calleeName(const InvocationExpressionSyntax& invocation) {
  switch (invocation.left->kind) {
    case SyntaxKind::IdentifierName:
      return invocation.left->as<IdentifierNameSyntax>().identifier.valueText();
    case SyntaxKind::SystemName:
      return invocation.left->as<SystemNameSyntax>().systemIdentifier.valueText();
    default:
      return {};
  }
}

const ExpressionSyntax* firstArgument(const InvocationExpressionSyntax& invocation) {
  if (!invocation.arguments)
    return nullptr;
  for (auto* argument : invocation.arguments->parameters) {
    if (!argument)
      continue;
    if (argument->kind == SyntaxKind::OrderedArgument) {
      const PropertyExprSyntax& property = *argument->as<OrderedArgumentSyntax>().expr;
      if (property.kind != SyntaxKind::SimplePropertyExpr)
        return nullptr;
      const SequenceExprSyntax& sequence =
          *property.as<SimplePropertyExprSyntax>().expr;
      if (sequence.kind != SyntaxKind::SimpleSequenceExpr)
        return nullptr;
      return sequence.as<SimpleSequenceExprSyntax>().expr;
    }
    if (argument->kind == SyntaxKind::NamedArgument) {
      const PropertyExprSyntax* property = argument->as<NamedArgumentSyntax>().expr;
      if (!property || property->kind != SyntaxKind::SimplePropertyExpr)
        return nullptr;
      const SequenceExprSyntax& sequence =
          *property->as<SimplePropertyExprSyntax>().expr;
      if (sequence.kind != SyntaxKind::SimpleSequenceExpr)
        return nullptr;
      return sequence.as<SimpleSequenceExprSyntax>().expr;
    }
  }
  return nullptr;
}

const ExpressionSyntax* argumentExpression(const ArgumentSyntax& argument) {
  if (argument.kind == SyntaxKind::OrderedArgument) {
    const PropertyExprSyntax* property = argument.as<OrderedArgumentSyntax>().expr;
    if (!property || property->kind != SyntaxKind::SimplePropertyExpr)
      return nullptr;
    const SequenceExprSyntax* sequence =
        property->as<SimplePropertyExprSyntax>().expr;
    if (!sequence || sequence->kind != SyntaxKind::SimpleSequenceExpr)
      return nullptr;
    return sequence->as<SimpleSequenceExprSyntax>().expr;
  }
  if (argument.kind == SyntaxKind::NamedArgument) {
    const PropertyExprSyntax* property = argument.as<NamedArgumentSyntax>().expr;
    if (!property || property->kind != SyntaxKind::SimplePropertyExpr)
      return nullptr;
    const SequenceExprSyntax* sequence =
        property->as<SimplePropertyExprSyntax>().expr;
    if (!sequence || sequence->kind != SyntaxKind::SimpleSequenceExpr)
      return nullptr;
    return sequence->as<SimpleSequenceExprSyntax>().expr;
  }
  return nullptr;
}

struct EvalContext {
  const Scope& scope;
  std::vector<Diagnostic>* diagnostics = nullptr;
  int depth = 0;
  /// Set while evaluating an assignment right-hand side, where unsized
  /// literals are context-determined by the other operand.
  bool assignmentRhs = false;
  /// Memoizes slang constant-expression probes within one evaluation.
  std::map<std::string, std::optional<int64_t>> constantCache;
};

WidthExpr evalImpl(const ExpressionSyntax& expr, EvalContext& context);
WidthExpr evalImplLocal(const ExpressionSyntax& expr, EvalContext& context);
WidthExpr widthImpl(const ExpressionSyntax& expr, EvalContext& context);

std::string_view systemCallName(const ExpressionSyntax& expr) {
  if (expr.kind != SyntaxKind::InvocationExpression)
    return {};
  const std::string_view name =
      calleeName(expr.as<InvocationExpressionSyntax>());
  if (name.empty() || name.front() != '$')
    return {};
  return name;
}

bool isKnownConstantSystemFunction(std::string_view name) {
  return name == "$clog2" || name == "$bits" || name == "$floor" ||
         name == "$ceil";
}

bool isConstantLiteralExpression(const ExpressionSyntax& expr) {
  switch (expr.kind) {
    case SyntaxKind::IntegerLiteralExpression:
    case SyntaxKind::IntegerVectorExpression:
    case SyntaxKind::UnbasedUnsizedLiteralExpression:
    case SyntaxKind::RealLiteralExpression:
    case SyntaxKind::StringLiteralExpression:
    case SyntaxKind::TimeLiteralExpression:
    case SyntaxKind::NullLiteralExpression:
      return true;
    default:
      return false;
  }
}

/// Returns true when every leaf of @p expr can be modelled by the slang
/// constant oracle: literals and parameters declared in the current scope.
/// Expressions touching signals, struct members or package scopes are left to
/// the local evaluator so the oracle is not invoked for non-constant data.
bool constantOracleEligible(const ExpressionSyntax& expr, const Scope& scope,
                            int depth = 0) {
  if (depth > MaxEvalDepth * 4)
    return false;
  const auto check = [&](const ExpressionSyntax* child) {
    return child && constantOracleEligible(*child, scope, depth + 1);
  };
  switch (expr.kind) {
    case SyntaxKind::IntegerLiteralExpression:
    case SyntaxKind::IntegerVectorExpression:
    case SyntaxKind::UnbasedUnsizedLiteralExpression:
    case SyntaxKind::RealLiteralExpression:
    case SyntaxKind::StringLiteralExpression:
    case SyntaxKind::TimeLiteralExpression:
    case SyntaxKind::NullLiteralExpression:
      return true;
    case SyntaxKind::IdentifierName: {
      const std::string name(
          expr.as<IdentifierNameSyntax>().identifier.valueText());
      return scope.resolve(name) == NameClass::Param;
    }
    case SyntaxKind::IdentifierSelectName:
      return false;
    case SyntaxKind::ParenthesizedExpression:
      return check(expr.as<ParenthesizedExpressionSyntax>().expression);
    case SyntaxKind::SignedCastExpression: {
      const auto& cast = expr.as<SignedCastExpressionSyntax>();
      return cast.inner && check(cast.inner->expression);
    }
    case SyntaxKind::ConcatenationExpression: {
      const auto& concat = expr.as<ConcatenationExpressionSyntax>();
      if (concat.expressions.empty())
        return false;
      for (const auto* element : concat.expressions) {
        if (!check(element))
          return false;
      }
      return true;
    }
    case SyntaxKind::MultipleConcatenationExpression: {
      const auto& concat = expr.as<MultipleConcatenationExpressionSyntax>();
      if (!check(concat.expression) || !concat.concatenation)
        return false;
      if (concat.concatenation->expressions.empty())
        return false;
      for (const auto* element : concat.concatenation->expressions) {
        if (!check(element))
          return false;
      }
      return true;
    }
    case SyntaxKind::ConditionalExpression: {
      const auto& conditional = expr.as<ConditionalExpressionSyntax>();
      if (!conditional.predicate || conditional.predicate->conditions.empty())
        return false;
      for (const auto* pattern : conditional.predicate->conditions) {
        if (!pattern || !pattern->expr || !check(pattern->expr))
          return false;
      }
      return check(conditional.left) && check(conditional.right);
    }
    case SyntaxKind::InvocationExpression: {
      const auto& invocation = expr.as<InvocationExpressionSyntax>();
      if (calleeName(invocation).empty())
        return false;
      if (!invocation.arguments)
        return true;
      for (const auto* argument : invocation.arguments->parameters) {
        if (!argument)
          return false;
        const ExpressionSyntax* expression = argumentExpression(*argument);
        if (!expression || !check(expression))
          return false;
      }
      return true;
    }
    default:
      break;
  }
  if (BinaryExpressionSyntax::isKind(expr.kind)) {
    const auto& binary = expr.as<BinaryExpressionSyntax>();
    if (isAssignmentKind(expr.kind))
      return check(binary.right);
    return check(binary.left) && check(binary.right);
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
      return check(expr.as<PrefixUnaryExpressionSyntax>().operand);
    default:
      return false;
  }
}

std::optional<int64_t> evaluateConstantExpression(const ExpressionSyntax& expr,
                                                  EvalContext& context) {
  if (isConstantLiteralExpression(expr))
    return std::nullopt;
  if (expr.kind == SyntaxKind::IdentifierName ||
      expr.kind == SyntaxKind::IdentifierSelectName)
    return std::nullopt;
  if (!constantOracleEligible(expr, context.scope))
    return std::nullopt;
  const Scope::WidthLookup* lookup = context.scope.widthLookup();
  if (!lookup)
    return std::nullopt;
  const std::string key = printCompact(expr);
  if (const auto cached = context.constantCache.find(key);
      cached != context.constantCache.end())
    return cached->second;
  // Preserve parameterization: never fold an expression that an override of
  // an overridable module parameter could change. Generate planning lookups
  // do not report override dependence here, so they still fold module
  // defaults for branch selection and loop bounds.
  if (lookup->expressionDependsOnOverride(expr)) {
    context.constantCache.emplace(key, std::nullopt);
    return std::nullopt;
  }
  const std::optional<int64_t> value = lookup->evaluateConstantCall(expr);
  context.constantCache.emplace(key, value);
  return value;
}

/// Combined width of the packed selectors on a named type (`byte_t [3:0]`).
/// Defined with the declaration-width helpers further down.
WidthExpr namedSelectorWidth(const NameSyntax& name, EvalContext& context);

WidthExpr evalUnary(const ExpressionSyntax& operand, EvalContext& context) {
  return evalImpl(operand, context);
}

WidthExpr selectorWidth(const ElementSelectSyntax& select, EvalContext& context) {
  if (!select.selector)
    return WidthExpr::unknown();
  const SelectorSyntax& selector = *select.selector;
  switch (selector.kind) {
    case SyntaxKind::BitSelect:
      return WidthExpr::constant(1);
    case SyntaxKind::SimpleRangeSelect: {
      auto& range = selector.as<RangeSelectSyntax>();
      WidthExpr left = evalImpl(*range.left, context);
      WidthExpr right = evalImpl(*range.right, context);
      if (left.isUnknown() || right.isUnknown())
        return WidthExpr::unknown();
      return WidthExpr::add(WidthExpr::sub(std::move(left), std::move(right)),
                            WidthExpr::constant(1));
    }
    case SyntaxKind::AscendingRangeSelect:
    case SyntaxKind::DescendingRangeSelect:
      return evalImpl(*selector.as<RangeSelectSyntax>().right, context);
    default:
      return WidthExpr::unknown();
  }
}

/// Width of a range selector for a *declaration* dimension or an MDA select.
/// Unlike selectorWidth's old expression rule this handles ascending constant
/// ranges (`[0:7]` is eight bits) and warns when a symbolic range is not
/// provably descending.
WidthExpr declaredSelectorWidth(const SelectorSyntax& selector, EvalContext& context,
                                bool warnOrientation) {
  switch (selector.kind) {
    case SyntaxKind::SimpleRangeSelect: {
      auto& range = selector.as<RangeSelectSyntax>();
      WidthExpr left = evalImpl(*range.left, context);
      WidthExpr right = evalImpl(*range.right, context);
      if (left.isUnknown() || right.isUnknown())
        return WidthExpr::unknown();
      if (left.isConstant() && right.isConstant()) {
        const int64_t lhs = left.value;
        const int64_t rhs = right.value;
        return WidthExpr::constant(lhs >= rhs ? lhs - rhs + 1 : rhs - lhs + 1);
      }
      if (warnOrientation && !(right.isConstant() && right.value == 0) &&
          context.diagnostics) {
        context.diagnostics->push_back(Diagnostic::warning(
            "mhdl::infer.range-orientation",
            "symbolic packed range is not provably descending; M1 assumes "
            "descending symbolic bounds",
            range.getFirstToken().location()));
      }
      return WidthExpr::add(WidthExpr::sub(std::move(left), std::move(right)),
                            WidthExpr::constant(1));
    }
    case SyntaxKind::AscendingRangeSelect:
    case SyntaxKind::DescendingRangeSelect:
      return evalImpl(*selector.as<RangeSelectSyntax>().right, context);
    default:
      return WidthExpr::unknown();
  }
}

/// Product of @a dims[from..], or Unknown when any dimension is unresolved.
WidthExpr productOfDimensions(const std::vector<WidthExpr>& dims, size_t from) {
  WidthExpr total = WidthExpr::constant(1);
  for (size_t i = from; i < dims.size(); ++i) {
    if (dims[i].isUnknown())
      return WidthExpr::unknown();
    total = WidthExpr::mul(std::move(total), dims[i]);
  }
  return total;
}

/// Packed shape of the base of an element-select chain. Defined after the
/// named-type lookup helpers it reuses.
std::optional<std::vector<WidthExpr>> shapeOfSelectBase(std::string_view name,
                                                        EvalContext& context);

/// Width of a chained packed select such as `a[i][j]` or `a[i][j:0]`.
///
/// Selects consume the declared dimensions from the front: a bit select yields
/// the remaining element dimensions, and a part-select yields its own range
/// multiplied by the dimensions after it. SystemVerilog forbids a select after
/// a part-select, so a longer chain is reported as a precise error instead of
/// being given an invented width.
WidthExpr selectChainWidth(std::string_view name,
                           const std::vector<const ElementSelectSyntax*>& selects,
                           EvalContext& context) {
  if (selects.empty())
    return WidthExpr::unknown();

  const std::optional<std::vector<WidthExpr>> shape =
      shapeOfSelectBase(name, context);
  if (!shape || shape->empty()) {
    // No declared/inferred shape: keep the legacy last-selector width rule.
    return selectorWidth(*selects.back(), context);
  }

  std::vector<WidthExpr> remaining = *shape;
  bool sawRange = false;
  WidthExpr rangeResult = WidthExpr::unknown();
  for (const ElementSelectSyntax* select : selects) {
    if (!select->selector)
      return WidthExpr::unknown();
    const SelectorSyntax& selector = *select->selector;
    if (sawRange) {
      if (context.diagnostics) {
        context.diagnostics->push_back(Diagnostic::error(
            "mhdl::infer.select-after-range-select",
            "'" + std::string(name) +
                "' chains a select after a part-select; SystemVerilog rejects "
                "selects after a range select (SelectAfterRangeSelect)",
            select->getFirstToken().location()));
      }
      return WidthExpr::unknown();
    }
    if (selector.kind == SyntaxKind::BitSelect) {
      if (remaining.empty())
        return WidthExpr::unknown();
      remaining.erase(remaining.begin());
      continue;
    }
    WidthExpr width = declaredSelectorWidth(selector, context, /* warnOrientation */ true);
    if (width.isUnknown() || remaining.empty())
      return WidthExpr::unknown();
    WidthExpr rest = productOfDimensions(remaining, 1);
    if (rest.isUnknown())
      return WidthExpr::unknown();
    rangeResult = WidthExpr::mul(std::move(width), std::move(rest));
    sawRange = true;
  }
  if (sawRange)
    return rangeResult;
  return productOfDimensions(remaining, 0);
}

/// Select chain width of an `ElementSelectExpression` (the plain SystemVerilog
/// form). A non-identifier base keeps the legacy last-selector rule.
WidthExpr elementSelectWidth(const ElementSelectExpressionSyntax& expr,
                             EvalContext& context) {
  const ExpressionSyntax* base = &expr;
  std::vector<const ElementSelectSyntax*> selects;
  while (base->kind == SyntaxKind::ElementSelectExpression) {
    auto& select = base->as<ElementSelectExpressionSyntax>();
    selects.push_back(select.select.get());
    base = select.left;
  }
  if (selects.empty() || base->kind != SyntaxKind::IdentifierName)
    return selects.empty()
               ? WidthExpr::unknown()
               : selectorWidth(*selects.back(), context);
  std::reverse(selects.begin(), selects.end());
  const std::string name(base->as<IdentifierNameSyntax>().identifier.valueText());
  return selectChainWidth(name, selects, context);
}

/// Select chain width of an `IdentifierSelectName` (the MetaHDL name-with-
/// selectors form, e.g. `a[i][j]`).
WidthExpr identifierSelectWidth(const IdentifierSelectNameSyntax& name,
                                EvalContext& context) {
  std::vector<const ElementSelectSyntax*> selects;
  selects.reserve(name.selectors.size());
  for (const ElementSelectSyntax* select : name.selectors) {
    if (select)
      selects.push_back(select);
  }
  return selectChainWidth(name.identifier.valueText(), selects, context);
}

/// Named typedef reference split into an optional package and a final name.
struct NamedTypeRef {
  std::string name;
  std::string package;
  size_t selectorCount = 0;
  bool valid = false;
};

std::string finalIdentifier(const NameSyntax& name) {
  switch (name.kind) {
    case SyntaxKind::IdentifierName:
      return std::string(name.as<IdentifierNameSyntax>().identifier.valueText());
    case SyntaxKind::IdentifierSelectName:
      return std::string(
          name.as<IdentifierSelectNameSyntax>().identifier.valueText());
    case SyntaxKind::ScopedName:
      return finalIdentifier(*name.as<ScopedNameSyntax>().right);
    default:
      return {};
  }
}

std::string leftmostIdentifier(const NameSyntax& name) {
  switch (name.kind) {
    case SyntaxKind::IdentifierName:
      return std::string(name.as<IdentifierNameSyntax>().identifier.valueText());
    case SyntaxKind::IdentifierSelectName:
      return std::string(
          name.as<IdentifierSelectNameSyntax>().identifier.valueText());
    case SyntaxKind::ScopedName:
      return leftmostIdentifier(*name.as<ScopedNameSyntax>().left);
    default:
      return {};
  }
}

/// Packed selectors attached to the final identifier of a named type
/// (`byte_t [3:0]`). More than zero makes the type a packed array.
size_t finalSelectorCount(const NameSyntax& name) {
  switch (name.kind) {
    case SyntaxKind::IdentifierName:
      return 0;
    case SyntaxKind::IdentifierSelectName:
      return name.as<IdentifierSelectNameSyntax>().selectors.size();
    case SyntaxKind::ScopedName:
      return finalSelectorCount(*name.as<ScopedNameSyntax>().right);
    default:
      return 1;
  }
}

NamedTypeRef splitNamedTypeRef(const NamedTypeSyntax& named) {
  NamedTypeRef result;
  const NameSyntax& name = *named.name;
  result.name = finalIdentifier(name);
  if (result.name.empty())
    return result;
  if (name.kind == SyntaxKind::ScopedName)
    result.package = leftmostIdentifier(*name.as<ScopedNameSyntax>().left);
  result.selectorCount = finalSelectorCount(name);
  result.valid = true;
  return result;
}

std::optional<NamedTypeRef> namedTypeRefOf(const DataTypeSyntax& type) {
  if (type.kind != SyntaxKind::NamedType)
    return std::nullopt;
  NamedTypeRef result = splitNamedTypeRef(type.as<NamedTypeSyntax>());
  if (!result.valid)
    return std::nullopt;
  return result;
}

const IbTypeInfo* lookupTypeInfo(std::string_view name, std::string_view package,
                                 EvalContext& context) {
  if (name.empty())
    return nullptr;
  // A module-body typedef shadows an IB typedef with the same name. An explicit
  // package qualifier never resolves to a local type.
  if (package.empty()) {
    if (const IbTypeInfo* local = context.scope.findLocalTypeInfo(name))
      return local;
  }
  const auto* lookup = context.scope.widthLookup();
  if (!lookup)
    return nullptr;
  return package.empty() ? lookup->findType(name, {})
                         : lookup->findType(name, package);
}

/// Packed shape of the base of an element-select chain. Declared module
/// signals and locals come from their type and unpacked dimensions; an
/// undeclared base uses the shape inferred from all of its select chains.
std::optional<std::vector<WidthExpr>> shapeOfSelectBase(std::string_view name,
                                                        EvalContext& context) {
  const NameClass kind = context.scope.resolve(name);
  if (kind == NameClass::Unknown) {
    if (const auto* lookup = context.scope.widthLookup()) {
      if (const auto* shape = lookup->findSignalShape(name))
        return *shape;
    }
    return std::nullopt;
  }
  if (kind != NameClass::ModuleSignal && kind != NameClass::Local)
    return std::nullopt;

  // Generate and procedural scopes may see declarations from an enclosing
  // scope; find the declaration that lexically owns @a name.
  const DataTypeSyntax* type = nullptr;
  size_t unpackedDims = 0;
  for (const Scope* current = &context.scope; current;
       current = current->parent()) {
    if (current->hasLocal(name)) {
      type = current->localType(name);
      unpackedDims = current->localUnpackedDims(name);
      break;
    }
    if (current->hasSignal(name)) {
      type = current->signalType(name);
      unpackedDims = current->signalUnpackedDims(name);
      break;
    }
  }
  if (!type)
    return std::nullopt;

  std::optional<std::vector<WidthExpr>> shape =
      packedTypeShape(*type, context.scope, context.diagnostics);
  if (!shape && type->kind == SyntaxKind::NamedType) {
    // A bare named type carries its typedef width; packedTypeShape returns
    // nullopt because it only handles named types with packed selectors.
    const std::optional<NamedTypeRef> ref = namedTypeRefOf(*type);
    if (ref && ref->selectorCount == 0) {
      const IbTypeInfo* info = lookupTypeInfo(ref->name, ref->package, context);
      if (info && !info->widthUnknown && info->width > 0 && !info->unpacked)
        shape = std::vector<WidthExpr>{WidthExpr::constant(info->width)};
    }
  }
  if (!shape)
    return std::nullopt;
  if (unpackedDims == 0)
    return shape;

  // Unpacked dimensions come before any packed dimensions in the select
  // order. Their widths stay symbolic; the element width after the last
  // unpacked select still resolves.
  std::vector<WidthExpr> expanded;
  expanded.reserve(unpackedDims + shape->size());
  for (size_t i = 0; i < unpackedDims; ++i)
    expanded.push_back(WidthExpr::unknown());
  expanded.insert(expanded.end(), shape->begin(), shape->end());
  return expanded;
}

/// `package::name` reference split into its parts.
struct PackageRef {
  std::string package;
  std::string name;
};

std::optional<PackageRef> splitPackageRef(const ScopedNameSyntax& scoped) {
  if (scoped.separator.kind != parsing::TokenKind::DoubleColon)
    return std::nullopt;
  if (scoped.left->kind != SyntaxKind::IdentifierName ||
      scoped.right->kind != SyntaxKind::IdentifierName)
    return std::nullopt;
  PackageRef result;
  result.package =
      std::string(scoped.left->as<IdentifierNameSyntax>().identifier.valueText());
  result.name =
      std::string(scoped.right->as<IdentifierNameSyntax>().identifier.valueText());
  if (result.package.empty() || result.name.empty())
    return std::nullopt;
  return result;
}

const WidthExpr* findScopedParamValue(const PackageRef& ref, EvalContext& context) {
  const auto* lookup = context.scope.widthLookup();
  return lookup ? lookup->findScopedParamValue(ref.package, ref.name) : nullptr;
}

/// A resolved member-access chain: `bus.pair.hi` -> base "bus", fields
/// {"pair", "hi"}.
struct MemberChain {
  std::string base;
  std::vector<std::string> fields;
};

bool collectMemberChain(const ExpressionSyntax& expr, MemberChain& chain,
                        int depth = 0) {
  if (depth > MaxEvalDepth)
    return false;
  switch (expr.kind) {
    case SyntaxKind::IdentifierName:
      if (!chain.base.empty())
        return false;
      chain.base =
          std::string(expr.as<IdentifierNameSyntax>().identifier.valueText());
      return !chain.base.empty();
    case SyntaxKind::IdentifierSelectName:
      // Selectors index the declared storage shape; the element type (and thus
      // its member layout) stays the named type.
      if (!chain.base.empty())
        return false;
      chain.base = std::string(
          expr.as<IdentifierSelectNameSyntax>().identifier.valueText());
      return !chain.base.empty();
    case SyntaxKind::ScopedName: {
      auto& scoped = expr.as<ScopedNameSyntax>();
      if (scoped.separator.kind != parsing::TokenKind::Dot)
        return false;
      if (!collectMemberChain(*scoped.left, chain, depth + 1))
        return false;
      if (scoped.right->kind != SyntaxKind::IdentifierName)
        return false;
      const std::string member(
          scoped.right->as<IdentifierNameSyntax>().identifier.valueText());
      if (member.empty())
        return false;
      chain.fields.push_back(member);
      return true;
    }
    case SyntaxKind::MemberAccessExpression: {
      auto& access = expr.as<MemberAccessExpressionSyntax>();
      if (!collectMemberChain(*access.left, chain, depth + 1))
        return false;
      const std::string member(access.name.valueText());
      if (member.empty())
        return false;
      chain.fields.push_back(member);
      return true;
    }
    case SyntaxKind::ElementSelectExpression:
      // A selected element of an array has the same element type.
      return collectMemberChain(
          *expr.as<ElementSelectExpressionSyntax>().left, chain, depth + 1);
    case SyntaxKind::ParenthesizedExpression:
      return collectMemberChain(
          *expr.as<ParenthesizedExpressionSyntax>().expression, chain, depth + 1);
    default:
      return false;
  }
}

const DataTypeSyntax* declaredTypeOf(std::string_view name, EvalContext& context) {
  switch (context.scope.resolve(name)) {
    case NameClass::Local:
      return context.scope.localType(name);
    case NameClass::ModuleSignal:
      return context.scope.signalType(name);
    case NameClass::Param:
      return context.scope.paramType(name);
    default:
      return nullptr;
  }
}

/// Layout of a member used as the base of a further member access. Inline
/// nested layouts are recorded on the member itself; a named member type is
/// chased through the module database.
const std::vector<IbTypeMemberInfo>* nestedMemberLayout(const IbTypeMemberInfo& member,
                                                        EvalContext& context) {
  if (!member.members.empty())
    return &member.members;
  if (member.typeName.empty())
    return nullptr;
  const IbTypeInfo* info =
      lookupTypeInfo(member.typeName, member.typePackage, context);
  if (!info || info->members.empty())
    return nullptr;
  return &info->members;
}

/// Width of `base.field` when @a chain is an interface member access, or
/// nullopt when @a chain does not start at an interface reference.
///
/// A known packed signal width is returned as expression evidence. An unknown
/// width, an unresolvable definition or a deeper chain stays Unknown without a
/// diagnostic: existence and modport direction are validated by the net-graph
/// walk, so this function never repeats an error.
std::optional<WidthExpr> interfaceMemberWidth(const MemberChain& chain,
                                              EvalContext& context) {
  const auto* lookup = context.scope.widthLookup();
  if (!lookup)
    return std::nullopt;
  const InterfaceReference* reference = lookup->findInterfaceReference(chain.base);
  if (!reference)
    return std::nullopt;
  if (chain.fields.size() != 1)
    return WidthExpr::unknown();
  const IbInterfaceInfo* definition =
      lookup->findInterfaceDefinition(reference->interfaceType);
  if (!definition)
    return WidthExpr::unknown();
  for (const auto& signal : definition->signals) {
    if (signal.name != chain.fields.front())
      continue;
    if (signal.widthUnknown || signal.width <= 0)
      return WidthExpr::unknown();
    return WidthExpr::constant(signal.width);
  }
  return WidthExpr::unknown();
}

WidthExpr memberWidthOfChain(const ExpressionSyntax& node, const MemberChain& chain,
                             EvalContext& context) {
  if (const std::optional<WidthExpr> width = interfaceMemberWidth(chain, context))
    return *width;
  std::string full = chain.base;
  for (const auto& field : chain.fields)
    full += (full.empty() ? "" : ".") + field;
  if (full.empty())
    full = printCompact(node);
  if (chain.base.empty() || chain.fields.empty()) {
    addM2Message(context.diagnostics, node,
                 "struct member access '" + full +
                     "' has no resolvable base signal");
    return WidthExpr::unknown();
  }

  const DataTypeSyntax* type = declaredTypeOf(chain.base, context);
  if (!type) {
    addM2Message(context.diagnostics, node,
                 "struct member access '" + full + "' has no declaration for '" +
                     chain.base + "'");
    return WidthExpr::unknown();
  }
  // Both named typedefs and inline struct/union records are described through
  // the shared resolver: the member layout (including nested inline records)
  // follows the packed width rules.
  TypeDescriptor descriptor = describeDeclaredType(*type, context.scope);
  if (!descriptor.resolved) {
    std::string typeText = printCompact(*type);
    addM2Message(context.diagnostics, node,
                 "struct member access '" + full + "' refers to type '" + typeText +
                     "' whose layout is unknown or ambiguous");
    return WidthExpr::unknown();
  }
  const std::string typeLabel =
      descriptor.typeName.empty()
          ? printCompact(*type)
          : (descriptor.typePackage.empty()
                 ? descriptor.typeName
                 : descriptor.typePackage + "::" + descriptor.typeName);

  const std::vector<IbTypeMemberInfo>* members = &descriptor.members;
  const IbTypeMemberInfo* member = nullptr;
  for (size_t i = 0; i < chain.fields.size(); ++i) {
    member = nullptr;
    for (const auto& candidate : *members) {
      if (candidate.name == chain.fields[i]) {
        member = &candidate;
        break;
      }
    }
    if (!member) {
      addM2Message(context.diagnostics, node,
                   "struct member access '" + full + "': type '" + typeLabel +
                       "' has no member '" + chain.fields[i] + "'");
      return WidthExpr::unknown();
    }
    if (i + 1 == chain.fields.size())
      break;
    members = nestedMemberLayout(*member, context);
    if (!members) {
      addM2Message(context.diagnostics, node,
                   "struct member access '" + full + "': member '" +
                       chain.fields[i] + "' has no resolvable struct/union layout");
      return WidthExpr::unknown();
    }
  }
  if (!member || member->widthUnknown || member->width <= 0) {
    addM2Message(context.diagnostics, node,
                 "struct member access '" + full +
                     "' has an unresolved packed width");
    return WidthExpr::unknown();
  }
  return WidthExpr::constant(member->width);
}

/// Packed width of a cast target type. Named types are resolved through the
/// module database; inline struct/union/enum and integer types use the
/// syntax-based width.
WidthExpr castTypeWidth(const DataTypeSyntax& type, const SyntaxNode& node,
                        EvalContext& context) {
  if (type.kind == SyntaxKind::NamedType) {
    const std::optional<NamedTypeRef> ref = namedTypeRefOf(type);
    if (ref) {
      const IbTypeInfo* info = lookupTypeInfo(ref->name, ref->package, context);
      if (info && info->unpacked) {
        addUnpackedCastError(context.diagnostics, node, printCompact(type));
        return WidthExpr::unknown();
      }
      if (info && !info->widthUnknown && info->width > 0) {
        if (ref->selectorCount == 0)
          return WidthExpr::constant(info->width);
        // A packed selector turns the cast target into a packed array of the
        // typedef: its width is the base width times every selector.
        const WidthExpr selectors =
            namedSelectorWidth(*type.as<NamedTypeSyntax>().name, context);
        if (!selectors.isUnknown())
          return WidthExpr::mul(WidthExpr::constant(info->width), selectors);
      }
    }
    addM2Message(context.diagnostics, node,
                 "cast to '" + printCompact(type) + "' has no resolvable width");
    return WidthExpr::unknown();
  }
  if ((type.kind == SyntaxKind::StructType || type.kind == SyntaxKind::UnionType) &&
      type.as<StructUnionTypeSyntax>().packed.kind == parsing::TokenKind::Unknown) {
    addUnpackedCastError(context.diagnostics, node, printCompact(type));
    return WidthExpr::unknown();
  }
  WidthExpr width = typeWidth(type, context.scope, nullptr);
  if (!width.isUnknown())
    return width;
  addM2Message(context.diagnostics, node,
               "cast to '" + printCompact(type) + "' has no resolvable width");
  return WidthExpr::unknown();
}

/// Packed width of a cast whose target the parser kept as a name.
///
/// `pair_t'(x)` is ambiguous at parse time: slang parses the target as an
/// IdentifierName and only semantic analysis knows it names a type. A name that
/// is a module-body typedef (or an IB typedef) is a type cast; a parameter,
/// signal or local variable stays a size cast and returns nullopt so the
/// existing size-expression path handles it.
std::optional<WidthExpr> namedTypeCastWidth(const ExpressionSyntax& target,
                                            const SyntaxNode& node,
                                            EvalContext& context) {
  std::string package;
  std::string name;
  const NameSyntax* nameSyntax = nullptr;
  switch (target.kind) {
    case SyntaxKind::IdentifierName:
      name = std::string(target.as<IdentifierNameSyntax>().identifier.valueText());
      nameSyntax = &target.as<IdentifierNameSyntax>();
      break;
    case SyntaxKind::IdentifierSelectName:
      name = std::string(
          target.as<IdentifierSelectNameSyntax>().identifier.valueText());
      nameSyntax = &target.as<IdentifierSelectNameSyntax>();
      break;
    case SyntaxKind::ScopedName: {
      auto& scoped = target.as<ScopedNameSyntax>();
      if (scoped.separator.kind != parsing::TokenKind::DoubleColon ||
          scoped.left->kind != SyntaxKind::IdentifierName)
        return std::nullopt;
      package =
          std::string(scoped.left->as<IdentifierNameSyntax>().identifier.valueText());
      if (package.empty())
        return std::nullopt;
      nameSyntax = scoped.right;
      switch (scoped.right->kind) {
        case SyntaxKind::IdentifierName:
          name = std::string(
              scoped.right->as<IdentifierNameSyntax>().identifier.valueText());
          break;
        case SyntaxKind::IdentifierSelectName:
          name = std::string(scoped.right->as<IdentifierSelectNameSyntax>()
                                 .identifier.valueText());
          break;
        default:
          return std::nullopt;
      }
      break;
    }
    default:
      return std::nullopt;
  }
  if (name.empty())
    return std::nullopt;
  // A parameter or a declared signal name is a value, not a type. An explicit
  // package qualifier cannot name a module value.
  if (package.empty() && context.scope.resolve(name) != NameClass::Unknown)
    return std::nullopt;

  const IbTypeInfo* info = nullptr;
  if (package.empty()) {
    info = context.scope.findLocalTypeInfo(name);
    if (!info) {
      const auto* lookup = context.scope.widthLookup();
      if (lookup)
        info = lookup->findType(name, {});
    }
  }
  else {
    const auto* lookup = context.scope.widthLookup();
    if (lookup)
      info = lookup->findType(name, package);
  }
  if (!info)
    return std::nullopt;
  if (info->unpacked) {
    addUnpackedCastError(context.diagnostics, node, printCompact(node));
    return WidthExpr::unknown();
  }
  if (info->widthUnknown || info->width <= 0) {
    addM2Message(context.diagnostics, node,
                 "cast to '" + printCompact(node) + "' has no resolvable width");
    return WidthExpr::unknown();
  }
  if (!nameSyntax)
    return WidthExpr::constant(info->width);
  const WidthExpr selectors = namedSelectorWidth(*nameSyntax, context);
  if (selectors.isUnknown()) {
    addM2Message(context.diagnostics, node,
                 "cast to '" + printCompact(node) + "' has no resolvable width");
    return WidthExpr::unknown();
  }
  if (selectors.isConstant() && selectors.value == 1)
    return WidthExpr::constant(info->width);
  return WidthExpr::mul(WidthExpr::constant(info->width), selectors);
}

/// Sum of the element widths of an assignment pattern. Only a direct target
/// type (or a type prefix on the pattern) can make a struct pattern's width
/// exact; a plain `'{...}` without context is only as wide as the elements it
/// spells out.
WidthExpr assignmentPatternWidth(const AssignmentPatternExpressionSyntax& expr,
                                 EvalContext& context) {
  if (expr.type)
    return castTypeWidth(*expr.type, expr, context);

  const std::string text = printCompact(expr);
  bool allKnown = true;
  WidthExpr total = WidthExpr::constant(0);
  auto addItems = [&](const auto& items) {
    for (auto* item : items) {
      if (!item) {
        allKnown = false;
        continue;
      }
      WidthExpr width = widthImpl(*item, context);
      if (width.isUnknown()) {
        allKnown = false;
        continue;
      }
      total = WidthExpr::add(std::move(total), std::move(width));
    }
  };

  const AssignmentPatternSyntax& pattern = *expr.pattern;
  switch (pattern.kind) {
    case SyntaxKind::SimpleAssignmentPattern:
      addItems(pattern.as<SimpleAssignmentPatternSyntax>().items);
      break;
    case SyntaxKind::ReplicatedAssignmentPattern: {
      auto& replicated = pattern.as<ReplicatedAssignmentPatternSyntax>();
      WidthExpr count = evalImpl(*replicated.countExpr, context);
      addItems(replicated.items);
      if (count.isUnknown())
        allKnown = false;
      if (allKnown)
        return WidthExpr::mul(std::move(count), std::move(total));
      break;
    }
    case SyntaxKind::StructuredAssignmentPattern: {
      auto& structured = pattern.as<StructuredAssignmentPatternSyntax>();
      for (auto* item : structured.items) {
        if (!item) {
          allKnown = false;
          continue;
        }
        // `default: value` fills the remaining members, whose number the
        // element list alone cannot determine.
        if (item->key->kind == SyntaxKind::DefaultPatternKeyExpression) {
          allKnown = false;
          continue;
        }
        WidthExpr width = widthImpl(*item->expr, context);
        if (width.isUnknown()) {
          allKnown = false;
          continue;
        }
        total = WidthExpr::add(std::move(total), std::move(width));
      }
      break;
    }
    default:
      allKnown = false;
      break;
  }

  if (allKnown)
    return total;
  addM2Message(context.diagnostics, expr,
               "assignment pattern '" + text +
                   "' has no contextual target type and its element widths are "
                   "not all known");
  return WidthExpr::unknown();
}

WidthExpr evalImplLocal(const ExpressionSyntax& expr, EvalContext& context) {
  if (expr.kind == SyntaxKind::IdentifierSelectName) {
    return WidthExpr::unknown();
  }
  if (expr.kind == SyntaxKind::ScopedName) {
    auto& scoped = expr.as<ScopedNameSyntax>();
    if (scoped.separator.kind == parsing::TokenKind::Dot) {
      // A struct member value is never a constant in this engine.
      return WidthExpr::unknown();
    }
    if (const auto ref = splitPackageRef(scoped)) {
      if (const WidthExpr* value = findScopedParamValue(*ref, context))
        return *value;
      addM2Message(context.diagnostics, expr,
                   "package reference '" + printCompact(expr) +
                       "' is not a known constant");
      return WidthExpr::unknown();
    }
    addM2Message(context.diagnostics, expr,
                 "package/scope reference '" + printCompact(expr) +
                     "' is not a known constant");
    return WidthExpr::unknown();
  }
  if (expr.kind == SyntaxKind::MemberAccessExpression)
    return WidthExpr::unknown();

  if (BinaryExpressionSyntax::isKind(expr.kind)) {
    auto& binary = expr.as<BinaryExpressionSyntax>();
    if (isAssignmentKind(expr.kind))
      return evalImpl(*binary.right, context);
    if (auto kind = valueBinaryKind(expr.kind)) {
      return WidthExpr::binary(*kind, evalImpl(*binary.left, context),
                               evalImpl(*binary.right, context));
    }
    if (isFoldableCompareOrLogicalKind(expr.kind)) {
      const WidthExpr left = evalImpl(*binary.left, context);
      const WidthExpr right = evalImpl(*binary.right, context);
      if (!left.isConstant() || !right.isConstant())
        return WidthExpr::unknown();
      bool result = false;
      switch (expr.kind) {
        case SyntaxKind::EqualityExpression:
          result = left.value == right.value;
          break;
        case SyntaxKind::InequalityExpression:
          result = left.value != right.value;
          break;
        case SyntaxKind::LessThanExpression:
          result = left.value < right.value;
          break;
        case SyntaxKind::LessThanEqualExpression:
          result = left.value <= right.value;
          break;
        case SyntaxKind::GreaterThanExpression:
          result = left.value > right.value;
          break;
        case SyntaxKind::GreaterThanEqualExpression:
          result = left.value >= right.value;
          break;
        case SyntaxKind::LogicalAndExpression:
          result = left.value != 0 && right.value != 0;
          break;
        case SyntaxKind::LogicalOrExpression:
          result = left.value != 0 || right.value != 0;
          break;
        default:
          return WidthExpr::unknown();
      }
      return WidthExpr::constant(result ? 1 : 0);
    }
    return WidthExpr::unknown();
  }

  switch (expr.kind) {
    case SyntaxKind::IntegerLiteralExpression:
    case SyntaxKind::IntegerVectorExpression:
    case SyntaxKind::UnbasedUnsizedLiteralExpression: {
      auto value = literalValue(expr);
      return value ? WidthExpr::constant(*value) : WidthExpr::unknown();
    }
    case SyntaxKind::IdentifierName: {
      const std::string name(expr.as<IdentifierNameSyntax>().identifier.valueText());
      if (const auto* lookup = context.scope.widthLookup()) {
        if (const WidthExpr* bound = lookup->findParamValue(name))
          return *bound;
      }
      const NameClass kind = context.scope.resolve(name);
      if (kind == NameClass::Param || kind == NameClass::Unknown)
        return WidthExpr::symbol(name);
      return WidthExpr::unknown();
    }
    case SyntaxKind::ParenthesizedExpression:
      return evalImpl(*expr.as<ParenthesizedExpressionSyntax>().expression, context);
    case SyntaxKind::UnaryPlusExpression:
      return evalUnary(*expr.as<PrefixUnaryExpressionSyntax>().operand, context);
    case SyntaxKind::UnaryMinusExpression: {
      WidthExpr operand = evalUnary(*expr.as<PrefixUnaryExpressionSyntax>().operand,
                                    context);
      if (operand.isConstant())
        return WidthExpr::constant(-operand.value);
      if (operand.isUnknown())
        return WidthExpr::unknown();
      return WidthExpr::sub(WidthExpr::constant(0), std::move(operand));
    }
    case SyntaxKind::UnaryBitwiseNotExpression: {
      WidthExpr operand = evalUnary(*expr.as<PrefixUnaryExpressionSyntax>().operand,
                                    context);
      return operand.isConstant() ? WidthExpr::constant(~operand.value)
                                  : WidthExpr::unknown();
    }
    case SyntaxKind::UnaryLogicalNotExpression: {
      const WidthExpr operand = evalUnary(
          *expr.as<PrefixUnaryExpressionSyntax>().operand, context);
      if (!operand.isConstant())
        return WidthExpr::unknown();
      return WidthExpr::constant(operand.value == 0 ? 1 : 0);
    }
    case SyntaxKind::UnaryBitwiseAndExpression:
    case SyntaxKind::UnaryBitwiseNandExpression:
    case SyntaxKind::UnaryBitwiseOrExpression:
    case SyntaxKind::UnaryBitwiseNorExpression:
    case SyntaxKind::UnaryBitwiseXorExpression:
    case SyntaxKind::UnaryBitwiseXnorExpression: {
      const auto& unary = expr.as<PrefixUnaryExpressionSyntax>();
      const WidthExpr operand = evalUnary(*unary.operand, context);
      if (!operand.isConstant())
        return WidthExpr::unknown();
      const std::optional<int64_t> width =
          reductionOperandWidth(*unary.operand, context.scope);
      if (!width)
        return WidthExpr::unknown();
      const uint64_t mask =
          *width >= 64 ? ~uint64_t{0} : (uint64_t{1} << *width) - 1;
      const uint64_t bits = static_cast<uint64_t>(operand.value) & mask;
      bool result = false;
      switch (expr.kind) {
        case SyntaxKind::UnaryBitwiseAndExpression:
          result = bits == mask;
          break;
        case SyntaxKind::UnaryBitwiseNandExpression:
          result = bits != mask;
          break;
        case SyntaxKind::UnaryBitwiseOrExpression:
          result = bits != 0;
          break;
        case SyntaxKind::UnaryBitwiseNorExpression:
          result = bits == 0;
          break;
        case SyntaxKind::UnaryBitwiseXorExpression:
          result = oddParity(bits);
          break;
        case SyntaxKind::UnaryBitwiseXnorExpression:
          result = !oddParity(bits);
          break;
        default:
          return WidthExpr::unknown();
      }
      return WidthExpr::constant(result ? 1 : 0);
    }
    case SyntaxKind::ConditionalExpression: {
      auto& conditional = expr.as<ConditionalExpressionSyntax>();
      const ExpressionSyntax* predicate = nullptr;
      if (!conditional.predicate->conditions.empty()) {
        const auto* pattern = *conditional.predicate->conditions.begin();
        if (pattern)
          predicate = pattern->expr;
      }
      WidthExpr predicateValue =
          predicate ? evalImpl(*predicate, context) : WidthExpr::unknown();
      WidthExpr left = evalImpl(*conditional.left, context);
      WidthExpr right = evalImpl(*conditional.right, context);
      if (predicateValue.isConstant())
        return predicateValue.value != 0 ? std::move(left) : std::move(right);
      if (left == right)
        return left;
      return WidthExpr::unknown();
    }
    case SyntaxKind::InvocationExpression: {
      auto& invocation = expr.as<InvocationExpressionSyntax>();
      const std::string_view name = calleeName(invocation);
      if (name == "$clog2") {
        const ExpressionSyntax* argument = firstArgument(invocation);
        if (!argument)
          return WidthExpr::unknown();
        WidthExpr value = evalImpl(*argument, context);
        if (value.isConstant())
          return WidthExpr::constant(clog2Value(value.value));
        if (value.isUnknown())
          return WidthExpr::unknown();
        if (const auto folded = evaluateConstantExpression(expr, context))
          return WidthExpr::constant(*folded);
        return WidthExpr::function("$clog2", {std::move(value)});
      }
      if (!invocation.arguments)
        return WidthExpr::unknown();
      for (const auto* argument : invocation.arguments->parameters) {
        if (!argument)
          return WidthExpr::unknown();
        const ExpressionSyntax* expression = argumentExpression(*argument);
        if (!expression)
          return WidthExpr::unknown();
        const WidthExpr value = evalImpl(*expression, context);
        if (!value.isConstant())
          return WidthExpr::unknown();
      }
      if (!name.empty() && name.front() == '$')
        return WidthExpr::unknown();
      if (const auto* lookup = context.scope.widthLookup()) {
        if (const auto value = lookup->evaluateConstantCall(expr))
          return WidthExpr::constant(*value);
      }
      return WidthExpr::unknown();
    }
    case SyntaxKind::CastExpression:
      // The value of a cast is not folded; width inference handles it.
      return WidthExpr::unknown();
    case SyntaxKind::SignedCastExpression:
      // Signing does not change the value.
      return evalImpl(*expr.as<SignedCastExpressionSyntax>().inner->expression,
                      context);
    default:
      return WidthExpr::unknown();
  }
}

WidthExpr evalImpl(const ExpressionSyntax& expr, EvalContext& context) {
  if (context.depth > MaxEvalDepth) {
    if (const auto value = evaluateConstantExpression(expr, context))
      return WidthExpr::constant(*value);
    return WidthExpr::unknown();
  }
  ++context.depth;
  struct Guard {
    int& depth;
    ~Guard() { --depth; }
  } guard{context.depth};

  WidthExpr result = evalImplLocal(expr, context);
  if (!result.isUnknown())
    return result;
  if (const auto value = evaluateConstantExpression(expr, context))
    return WidthExpr::constant(*value);
  if (const std::string_view name = systemCallName(expr); !name.empty()) {
    const Scope::WidthLookup* lookup = context.scope.widthLookup();
    const bool knownConstant = isKnownConstantSystemFunction(name);
    // Known constant system functions stay behind the oracle-eligibility gate:
    // a call whose argument the oracle cannot model (a signal, a member select)
    // is ordinary unresolved width, not an inherently non-constant system
    // call. Inherently non-constant system calls ($display, $finish, ...) warn
    // even when their argument is a parameter/member select the oracle cannot
    // model, and even when the argument depends on an overridable parameter.
    const bool eligible =
        !knownConstant || constantOracleEligible(expr, context.scope);
    const bool suppressedOverride =
        knownConstant && lookup && lookup->expressionDependsOnOverride(expr);
    if (eligible && !suppressedOverride)
      addConstantCallWarning(context.diagnostics, expr, name);
  }
  return result;
}

WidthExpr widthImpl(const ExpressionSyntax& expr, EvalContext& context) {
  if (context.depth > MaxEvalDepth)
    return WidthExpr::unknown();
  ++context.depth;
  struct Guard {
    int& depth;
    ~Guard() { --depth; }
  } guard{context.depth};

  if (auto width = literalWidth(expr))
    return WidthExpr::constant(*width);

  if (BinaryExpressionSyntax::isKind(expr.kind)) {
    auto& binary = expr.as<BinaryExpressionSyntax>();
    if (isAssignmentKind(expr.kind))
      return widthImpl(*binary.right, context);
    if (isArithmeticKind(expr.kind) || isBitwiseKind(expr.kind)) {
      WidthExpr left = widthImpl(*binary.left, context);
      WidthExpr right = widthImpl(*binary.right, context);
      if (context.assignmentRhs) {
        const bool leftUnsized = isUnsizedLiteralWidth(*binary.left);
        const bool rightUnsized = isUnsizedLiteralWidth(*binary.right);
        if (leftUnsized && !rightUnsized)
          return right;
        if (rightUnsized && !leftUnsized)
          return left;
      }
      return WidthExpr::max(std::move(left), std::move(right));
    }
    if (isShiftKind(expr.kind))
      return widthImpl(*binary.left, context);
    if (isComparisonOrLogicalKind(expr.kind))
      return WidthExpr::constant(1);
    return WidthExpr::unknown();
  }

  switch (expr.kind) {
    case SyntaxKind::IdentifierName: {
      const std::string name(expr.as<IdentifierNameSyntax>().identifier.valueText());
      const NameClass kind = context.scope.resolve(name);
      if (kind == NameClass::Local) {
        if (const auto* type = context.scope.localType(name))
          return typeWidth(*type, context.scope, context.diagnostics);
        return WidthExpr::unknown();
      }
      if (kind == NameClass::ModuleSignal || kind == NameClass::Unknown) {
        if (const auto* lookup = context.scope.widthLookup()) {
          if (const WidthExpr* width = lookup->findSignalWidth(name))
            return *width;
        }
        if (kind == NameClass::ModuleSignal) {
          if (const auto* type = context.scope.signalType(name))
            return typeWidth(*type, context.scope, context.diagnostics);
          return WidthExpr::constant(1);
        }
        // Implicit nets stay unresolved until the oracle or an assignment
        // constrains them.
        return WidthExpr::unknown();
      }
      if (kind == NameClass::Param) {
        if (const auto* type = context.scope.paramType(name)) {
          const bool defaultImplicit =
              type->kind == SyntaxKind::ImplicitType &&
              type->as<ImplicitTypeSyntax>().dimensions.empty() &&
              !type->as<ImplicitTypeSyntax>().signing;
          if (!defaultImplicit) {
            WidthExpr declared = typeWidth(*type, context.scope, context.diagnostics);
            if (!declared.isUnknown())
              return declared;
          }
        }
        if (const auto* defaultValue = context.scope.paramDefault(name)) {
          WidthExpr width = widthImpl(*defaultValue, context);
          if (!width.isUnknown())
            return width;
        }
        // mhdlc gives parameters the 32-bit integer default when no dimension
        // is declared.
        return WidthExpr::constant(32);
      }
      return WidthExpr::unknown();
    }
    case SyntaxKind::ParenthesizedExpression:
      return widthImpl(*expr.as<ParenthesizedExpressionSyntax>().expression, context);
    case SyntaxKind::ElementSelectExpression:
      return elementSelectWidth(expr.as<ElementSelectExpressionSyntax>(), context);
    case SyntaxKind::IdentifierSelectName:
      return identifierSelectWidth(expr.as<IdentifierSelectNameSyntax>(), context);
    case SyntaxKind::ScopedName: {
      auto& scoped = expr.as<ScopedNameSyntax>();
      if (scoped.separator.kind == parsing::TokenKind::Dot) {
        MemberChain chain;
        if (collectMemberChain(expr, chain))
          return memberWidthOfChain(expr, chain, context);
        addM2Message(context.diagnostics, expr,
                     "struct member access '" + printCompact(expr) +
                         "' is not a simple member chain");
        return WidthExpr::unknown();
      }
      if (const auto ref = splitPackageRef(scoped)) {
        // An untyped package constant behaves like a module parameter without a
        // declared type: the default integer width.
        if (findScopedParamValue(*ref, context))
          return WidthExpr::constant(32);
        addM2Message(context.diagnostics, expr,
                     "package reference '" + printCompact(expr) +
                         "' is not a known constant");
        return WidthExpr::unknown();
      }
      addM2Message(context.diagnostics, expr,
                   "package/scope reference '" + printCompact(expr) +
                       "' has no resolvable width");
      return WidthExpr::unknown();
    }
    case SyntaxKind::ConcatenationExpression: {
      WidthExpr total = WidthExpr::constant(0);
      for (auto* element : expr.as<ConcatenationExpressionSyntax>().expressions) {
        if (!element)
          continue;
        WidthExpr width = widthImpl(*element, context);
        if (width.isUnknown())
          return WidthExpr::unknown();
        total = WidthExpr::add(std::move(total), std::move(width));
      }
      return total;
    }
    case SyntaxKind::MultipleConcatenationExpression: {
      auto& concat = expr.as<MultipleConcatenationExpressionSyntax>();
      WidthExpr count = evalImpl(*concat.expression, context);
      WidthExpr total = WidthExpr::constant(0);
      for (auto* element : concat.concatenation->expressions) {
        if (!element)
          continue;
        WidthExpr width = widthImpl(*element, context);
        if (width.isUnknown())
          return WidthExpr::unknown();
        total = WidthExpr::add(std::move(total), std::move(width));
      }
      if (count.isUnknown())
        return WidthExpr::unknown();
      return WidthExpr::mul(std::move(count), std::move(total));
    }
    case SyntaxKind::UnaryLogicalNotExpression:
    case SyntaxKind::UnaryBitwiseAndExpression:
    case SyntaxKind::UnaryBitwiseNandExpression:
    case SyntaxKind::UnaryBitwiseOrExpression:
    case SyntaxKind::UnaryBitwiseNorExpression:
    case SyntaxKind::UnaryBitwiseXorExpression:
    case SyntaxKind::UnaryBitwiseXnorExpression:
      return WidthExpr::constant(1);
    case SyntaxKind::UnaryPlusExpression:
    case SyntaxKind::UnaryMinusExpression:
    case SyntaxKind::UnaryBitwiseNotExpression:
    case SyntaxKind::UnaryPreincrementExpression:
    case SyntaxKind::UnaryPredecrementExpression:
      return widthImpl(*expr.as<PrefixUnaryExpressionSyntax>().operand, context);
    case SyntaxKind::PostincrementExpression:
    case SyntaxKind::PostdecrementExpression:
      return widthImpl(*expr.as<PostfixUnaryExpressionSyntax>().operand, context);
    case SyntaxKind::ConditionalExpression: {
      auto& conditional = expr.as<ConditionalExpressionSyntax>();
      WidthExpr left = widthImpl(*conditional.left, context);
      WidthExpr right = widthImpl(*conditional.right, context);
      if (context.assignmentRhs) {
        const bool leftUnsized = isUnsizedLiteralWidth(*conditional.left);
        const bool rightUnsized = isUnsizedLiteralWidth(*conditional.right);
        if (leftUnsized && !rightUnsized)
          return right;
        if (rightUnsized && !leftUnsized)
          return left;
      }
      return WidthExpr::max(std::move(left), std::move(right));
    }
    case SyntaxKind::InvocationExpression: {
      auto& invocation = expr.as<InvocationExpressionSyntax>();
      const std::string_view name = calleeName(invocation);
      if (name == "$clog2") {
        const ExpressionSyntax* argument = firstArgument(invocation);
        if (!argument)
          return WidthExpr::constant(32);
        WidthExpr value = evalImpl(*argument, context);
        if (value.isConstant())
          return WidthExpr::constant(32);
        if (value.isUnknown())
          return WidthExpr::constant(32);
        return WidthExpr::function("$clog2", {std::move(value)});
      }
      if (name == "$bits")
        return WidthExpr::constant(32);
      if (!name.empty() && name.front() != '$') {
        if (const auto* type = context.scope.subroutineReturnType(name))
          return typeWidth(*type, context.scope, context.diagnostics);
      }
      return WidthExpr::unknown();
    }
    case SyntaxKind::CastExpression: {
      auto& cast = expr.as<CastExpressionSyntax>();
      const ExpressionSyntax& target = *cast.left;
      if (DataTypeSyntax::isKind(target.kind))
        return castTypeWidth(static_cast<const DataTypeSyntax&>(target), expr,
                             context);
      // A cast target the parser kept as a name may be a named type
      // (`pair_t'(x)`) rather than a size expression (`W'(x)`).
      if (std::optional<WidthExpr> named =
              namedTypeCastWidth(target, expr, context))
        return *named;
      // Size cast: `8'(x)`, `W'(x)`; the constant expression is the bit width.
      // Evaluate the size without reporting its own nested diagnostics: an
      // unresolved size is reported once, as a cast.
      EvalContext sizeContext{context.scope, nullptr, context.depth};
      WidthExpr size = evalImpl(target, sizeContext);
      if (size.isUnknown()) {
        addM2Message(context.diagnostics, expr,
                     "cast '" + printCompact(expr) +
                         "' has no resolvable size expression");
        return WidthExpr::unknown();
      }
      return size;
    }
    case SyntaxKind::SignedCastExpression:
      // `signed'(x)`/`unsigned'(x)` preserve the operand width.
      return widthImpl(*expr.as<SignedCastExpressionSyntax>().inner->expression,
                       context);
    case SyntaxKind::MemberAccessExpression: {
      MemberChain chain;
      if (collectMemberChain(expr, chain))
        return memberWidthOfChain(expr, chain, context);
      addM2Message(context.diagnostics, expr,
                   "struct member access '" + printCompact(expr) +
                       "' is not a simple member chain");
      return WidthExpr::unknown();
    }
    case SyntaxKind::AssignmentPatternExpression:
      return assignmentPatternWidth(expr.as<AssignmentPatternExpressionSyntax>(),
                                    context);
    case SyntaxKind::ValueRangeExpression:
    case SyntaxKind::InsideExpression:
      return WidthExpr::constant(1);
    case SyntaxKind::MinTypMaxExpression:
      return widthImpl(*expr.as<MinTypMaxExpressionSyntax>().typ, context);
    case SyntaxKind::BadExpression:
      return widthImpl(*expr.as<BadExpressionSyntax>().expr, context);
    case SyntaxKind::UnbasedUnsizedLiteralExpression:
      return WidthExpr::constant(1);
    case SyntaxKind::StringLiteralExpression:
    case SyntaxKind::RealLiteralExpression:
    case SyntaxKind::TimeLiteralExpression:
    case SyntaxKind::NullLiteralExpression:
    case SyntaxKind::EmptyQueueExpression:
    case SyntaxKind::EmptyArgument:
    case SyntaxKind::NewArrayExpression:
    case SyntaxKind::NewClassExpression:
    case SyntaxKind::StreamingConcatenationExpression:
      return WidthExpr::unknown();
    default:
      break;
  }

  if (NameSyntax::isKind(expr.kind) || DataTypeSyntax::isKind(expr.kind))
    return WidthExpr::unknown();

  // Unknown expression forms are left unresolved rather than guessed at.
  return WidthExpr::unknown();
}

/// Width inference with an optional contextual target width. Only a plain
/// `'{...}` (no explicit type prefix) consumes the context; everything else is
/// context-independent.
WidthExpr widthWithTarget(const ExpressionSyntax& expr, EvalContext& context,
                          const WidthExpr* targetWidth) {
  if (targetWidth && !targetWidth->isUnknown() &&
      expr.kind == SyntaxKind::AssignmentPatternExpression) {
    auto& pattern = expr.as<AssignmentPatternExpressionSyntax>();
    if (!pattern.type)
      return *targetWidth;
  }
  return widthImpl(expr, context);
}

} // namespace

WidthExpr WidthExpr::unknown() { return WidthExpr{}; }

WidthExpr WidthExpr::constant(int64_t value) {
  WidthExpr result;
  result.kind = Kind::Constant;
  result.value = value;
  return result;
}

WidthExpr WidthExpr::symbol(std::string name) {
  WidthExpr result;
  result.kind = Kind::Symbol;
  result.name = std::move(name);
  return result;
}

WidthExpr WidthExpr::function(std::string name, std::vector<WidthExpr> args) {
  WidthExpr result;
  result.kind = Kind::Function;
  result.name = std::move(name);
  result.args = std::move(args);
  return result;
}

WidthExpr WidthExpr::max(WidthExpr left, WidthExpr right) {
  if (left.isUnknown())
    return right;
  if (right.isUnknown())
    return left;
  if (left == right)
    return left;

  // Flatten nested joins so re-joining an already joined width is a no-op.
  // Arguments are sorted by their canonical text, which gives the result a
  // deterministic structure that structural equality can compare.
  std::vector<WidthExpr> args;
  auto append = [&args](WidthExpr value) {
    if (value.kind == Kind::Max)
      args.insert(args.end(), std::make_move_iterator(value.args.begin()),
                  std::make_move_iterator(value.args.end()));
    else
      args.push_back(std::move(value));
  };
  append(std::move(left));
  append(std::move(right));

  std::sort(args.begin(), args.end(), [](const WidthExpr& lhs, const WidthExpr& rhs) {
    return lhs.toString() < rhs.toString();
  });
  args.erase(std::unique(args.begin(), args.end()), args.end());
  if (args.size() == 1)
    return std::move(args.front());

  // Constants fold into one widest constant even next to symbolic operands:
  // max(c1, ..., s1, ...) == max(max(c1, ...), s1, ...). Keeping every
  // constant only makes the spelled max longer.
  std::vector<WidthExpr> folded;
  int64_t widest = 0;
  for (auto& arg : args) {
    if (arg.isConstant())
      widest = std::max(widest, arg.value);
    else
      folded.push_back(std::move(arg));
  }
  if (folded.size() != args.size())
    folded.push_back(constant(widest));

  std::sort(folded.begin(), folded.end(),
            [](const WidthExpr& lhs, const WidthExpr& rhs) {
              return lhs.toString() < rhs.toString();
            });
  folded.erase(std::unique(folded.begin(), folded.end()), folded.end());
  if (folded.size() == 1)
    return std::move(folded.front());

  WidthExpr result;
  result.kind = Kind::Max;
  result.args = std::move(folded);
  return result;
}

namespace {

/// Simplifies one decrement-times-add form produced when a genvar's symbolic
/// spelling is substituted into the last loop iteration:
/// `(X - 1) * Y + Y` and its commutative forms become `X * Y`.
std::optional<WidthExpr> simplifyDecrementMulAdd(const WidthExpr& mulCandidate,
                                                const WidthExpr& addend) {
  if (mulCandidate.kind != WidthExpr::Kind::Mul ||
      mulCandidate.args.size() != 2)
    return std::nullopt;
  const auto tryMatch = [&](const WidthExpr& base, const WidthExpr& factor)
      -> std::optional<WidthExpr> {
    if (base.kind == WidthExpr::Kind::Sub && base.args.size() == 2 &&
        base.args[1].isConstant() && base.args[1].value == 1 &&
        factor == addend) {
      return WidthExpr::mul(base.args[0], factor);
    }
    return std::nullopt;
  };
  if (auto result = tryMatch(mulCandidate.args[0], mulCandidate.args[1]))
    return result;
  if (auto result = tryMatch(mulCandidate.args[1], mulCandidate.args[0]))
    return result;
  return std::nullopt;
}

} // namespace

WidthExpr WidthExpr::binary(Kind kind, WidthExpr left, WidthExpr right) {
  if (left.isUnknown() || right.isUnknown())
    return unknown();

  if (left.isConstant() && right.isConstant()) {
    const int64_t a = left.value;
    const int64_t b = right.value;
    switch (kind) {
      case Kind::Add:
        return constant(a + b);
      case Kind::Sub:
        return constant(a - b);
      case Kind::Mul:
        return constant(a * b);
      case Kind::Div:
        if (b == 0)
          return unknown();
        return constant(a / b);
      case Kind::Mod:
        if (b == 0)
          return unknown();
        return constant(a % b);
      case Kind::Power: {
        if (b < 0 || b > 62)
          return unknown();
        int64_t result = 1;
        for (int64_t i = 0; i < b; ++i)
          result *= a;
        return constant(result);
      }
      default:
        break;
    }
  }

  switch (kind) {
    case Kind::Add:
      if (left.isConstant() && left.value == 0)
        return right;
      if (right.isConstant() && right.value == 0)
        return left;
      if (right.isConstant() && right.value < 0)
        return binary(Kind::Sub, std::move(left), constant(-right.value));
      if (auto simplified = simplifyDecrementMulAdd(left, right))
        return std::move(*simplified);
      if (auto simplified = simplifyDecrementMulAdd(right, left))
        return std::move(*simplified);
      // (x + c1) + c2 -> x + (c1 + c2); (x - c1) + c2 -> x + (c2 - c1)
      if (right.isConstant() && left.kind == Kind::Add &&
          left.args.size() == 2 && left.args[1].isConstant()) {
        const int64_t c = left.args[1].value + right.value;
        WidthExpr first = std::move(left.args[0]);
        return c == 0 ? first
                      : (c > 0 ? binary(Kind::Add, std::move(first), constant(c))
                               : binary(Kind::Sub, std::move(first), constant(-c)));
      }
      if (right.isConstant() && left.kind == Kind::Sub &&
          left.args.size() == 2 && left.args[1].isConstant()) {
        const int64_t c = right.value - left.args[1].value;
        WidthExpr first = std::move(left.args[0]);
        return c == 0 ? first
                      : (c > 0 ? binary(Kind::Add, std::move(first), constant(c))
                               : binary(Kind::Sub, std::move(first), constant(-c)));
      }
      break;
    case Kind::Sub:
      if (right.isConstant() && right.value == 0)
        return left;
      if (left == right)
        return constant(0);
      if (right.isConstant() && right.value < 0)
        return binary(Kind::Add, std::move(left), constant(-right.value));
      if (right.isConstant() && left.kind == Kind::Add &&
          left.args.size() == 2 && left.args[1].isConstant()) {
        const int64_t c = left.args[1].value - right.value;
        WidthExpr first = std::move(left.args[0]);
        return c == 0 ? first
                      : (c > 0 ? binary(Kind::Add, std::move(first), constant(c))
                               : binary(Kind::Sub, std::move(first), constant(-c)));
      }
      break;
    case Kind::Mul:
      if ((left.isConstant() && left.value == 0) ||
          (right.isConstant() && right.value == 0))
        return constant(0);
      if (left.isConstant() && left.value == 1)
        return right;
      if (right.isConstant() && right.value == 1)
        return left;
      break;
    case Kind::Div:
      if (right.isConstant() && right.value == 1)
        return left;
      break;
    case Kind::Mod:
      if (right.isConstant() && right.value == 1)
        return constant(0);
      break;
    default:
      break;
  }

  WidthExpr result;
  result.kind = kind;
  result.args.push_back(std::move(left));
  result.args.push_back(std::move(right));
  return result;
}

bool WidthExpr::containsMax() const {
  if (kind == Kind::Max)
    return true;
  for (const auto& arg : args) {
    if (arg.containsMax())
      return true;
  }
  return false;
}

bool WidthExpr::containsUnknown() const {
  if (kind == Kind::Unknown)
    return true;
  for (const auto& arg : args) {
    if (arg.containsUnknown())
      return true;
  }
  return false;
}

std::optional<int64_t> WidthExpr::constantValue() const {
  switch (kind) {
    case Kind::Constant:
      return value;
    case Kind::Max: {
      if (args.size() != 2)
        return std::nullopt;
      auto left = args[0].constantValue();
      auto right = args[1].constantValue();
      if (!left || !right)
        return std::nullopt;
      return std::max(*left, *right);
    }
    case Kind::Function: {
      if (name == "$clog2" && args.size() == 1) {
        auto value = args[0].constantValue();
        if (!value)
          return std::nullopt;
        return clog2Value(*value);
      }
      return std::nullopt;
    }
    case Kind::Add:
    case Kind::Sub:
    case Kind::Mul:
    case Kind::Div:
    case Kind::Mod:
    case Kind::Power: {
      if (args.size() != 2)
        return std::nullopt;
      auto left = args[0].constantValue();
      auto right = args[1].constantValue();
      if (!left || !right)
        return std::nullopt;
      return binary(kind, constant(*left), constant(*right)).constantValue();
    }
    default:
      return std::nullopt;
  }
}

namespace {

int precedence(WidthExpr::Kind kind) {
  switch (kind) {
    case WidthExpr::Kind::Add:
    case WidthExpr::Kind::Sub:
      return 1;
    case WidthExpr::Kind::Mul:
    case WidthExpr::Kind::Div:
    case WidthExpr::Kind::Mod:
      return 2;
    case WidthExpr::Kind::Power:
      return 3;
    case WidthExpr::Kind::Max:
    case WidthExpr::Kind::Function:
      return 4;
    default:
      return 5;
  }
}

std::string printWidth(const WidthExpr& expr, int parentPrecedence, bool isRight,
                       bool ternaryMax = false) {
  switch (expr.kind) {
    case WidthExpr::Kind::Unknown:
      return "?";
    case WidthExpr::Kind::Constant:
      return std::to_string(expr.value);
    case WidthExpr::Kind::Symbol:
      return expr.name;
    case WidthExpr::Kind::Max: {
      if (ternaryMax) {
        // A symbolic max emitted into a range must be a legal constant
        // expression: pair the operands into nested conditionals,
        // max(a, b) -> ((a > b) ? a : b). Each round halves the number of
        // parts, so an operand is repeated O(log n) times; a left fold would
        // repeat the text built so far twice per operand, O(2^n) times.
        if (expr.args.empty())
          return "?";
        std::vector<std::string> parts;
        for (const auto& arg : expr.args)
          parts.push_back(printWidth(arg, 0, false, true));
        while (parts.size() > 1) {
          std::vector<std::string> next;
          for (size_t i = 0; i < parts.size(); i += 2) {
            if (i + 1 == parts.size()) {
              next.push_back(std::move(parts[i]));
              continue;
            }
            next.push_back("((" + parts[i] + " > " + parts[i + 1] + ") ? " + parts[i] +
                           " : " + parts[i + 1] + ")");
          }
          parts = std::move(next);
        }
        return std::move(parts.front());
      }
      std::string result = "max(";
      for (size_t i = 0; i < expr.args.size(); ++i) {
        if (i)
          result += ", ";
        result += printWidth(expr.args[i], 0, false, ternaryMax);
      }
      result += ")";
      return result;
    }
    case WidthExpr::Kind::Function: {
      std::string result = expr.name + "(";
      for (size_t i = 0; i < expr.args.size(); ++i) {
        if (i)
          result += ", ";
        result += printWidth(expr.args[i], 0, false, ternaryMax);
      }
      result += ")";
      return result;
    }
    case WidthExpr::Kind::Add:
    case WidthExpr::Kind::Sub:
    case WidthExpr::Kind::Mul:
    case WidthExpr::Kind::Div:
    case WidthExpr::Kind::Mod:
    case WidthExpr::Kind::Power: {
      const char* op = "+";
      switch (expr.kind) {
        case WidthExpr::Kind::Add:
          op = "+";
          break;
        case WidthExpr::Kind::Sub:
          op = "-";
          break;
        case WidthExpr::Kind::Mul:
          op = "*";
          break;
        case WidthExpr::Kind::Div:
          op = "/";
          break;
        case WidthExpr::Kind::Mod:
          op = "%";
          break;
        case WidthExpr::Kind::Power:
          op = "**";
          break;
        default:
          break;
      }
      const int prec = precedence(expr.kind);
      std::string left =
          printWidth(expr.args[0], prec, false, ternaryMax);
      std::string right =
          printWidth(expr.args[1], prec, true, ternaryMax);
      std::string result = left + " " + op + " " + right;
      if (prec < parentPrecedence || (prec == parentPrecedence && isRight &&
                                      expr.kind != WidthExpr::Kind::Power))
        return "(" + result + ")";
      return result;
    }
  }
  return "?";
}

} // namespace

std::string WidthExpr::toString() const { return printWidth(*this, 0, false); }

WidthExpr evalConstant(const ExpressionSyntax& expr, const Scope& scope) {
  EvalContext context{scope, nullptr};
  return evalImpl(expr, context);
}

WidthExpr evalConstant(const ExpressionSyntax& expr, const Scope& scope,
                       std::vector<Diagnostic>& diagnostics) {
  EvalContext context{scope, &diagnostics};
  return evalImpl(expr, context);
}

WidthExpr inferWidth(const ExpressionSyntax& expr, const Scope& scope) {
  EvalContext context{scope, nullptr};
  return widthWithTarget(expr, context, nullptr);
}

WidthExpr inferWidth(const ExpressionSyntax& expr, const Scope& scope,
                     std::vector<Diagnostic>& diagnostics) {
  EvalContext context{scope, &diagnostics};
  return widthWithTarget(expr, context, nullptr);
}

WidthExpr inferWidth(const ExpressionSyntax& expr, const Scope& scope,
                     std::vector<Diagnostic>& diagnostics,
                     const WidthExpr* targetWidth) {
  EvalContext context{scope, &diagnostics};
  return widthWithTarget(expr, context, targetWidth);
}

WidthExpr inferAssignmentWidth(const ExpressionSyntax& expr, const Scope& scope) {
  EvalContext context{scope, nullptr, 0, true};
  return widthWithTarget(expr, context, nullptr);
}

WidthExpr inferAssignmentWidth(const ExpressionSyntax& expr, const Scope& scope,
                               std::vector<Diagnostic>& diagnostics,
                               const WidthExpr* targetWidth) {
  EvalContext context{scope, &diagnostics, 0, true};
  return widthWithTarget(expr, context, targetWidth);
}

WidthExpr packedDimensionsWidth(
    const SyntaxList<VariableDimensionSyntax>& dimensions, const Scope& scope,
    std::vector<Diagnostic>* diagnostics) {
  WidthExpr total = WidthExpr::constant(1);
  for (const VariableDimensionSyntax* dimension : dimensions) {
    if (!dimension)
      return WidthExpr::unknown();
    const WidthExpr width = dimensionWidth(*dimension, scope, diagnostics);
    if (width.isUnknown())
      return WidthExpr::unknown();
    total = WidthExpr::mul(std::move(total), width);
  }
  return total;
}

WidthExpr dimensionWidth(const VariableDimensionSyntax& dimension, const Scope& scope,
                         std::vector<Diagnostic>* diagnostics) {
  if (!dimension.specifier)
    return WidthExpr::unknown();
  if (dimension.specifier->kind != SyntaxKind::RangeDimensionSpecifier)
    return WidthExpr::unknown();
  const SelectorSyntax* selector =
      dimension.specifier->as<RangeDimensionSpecifierSyntax>().selector;
  if (!selector)
    return WidthExpr::unknown();

  EvalContext context{scope, diagnostics};
  if (RangeSelectSyntax::isKind(selector->kind))
    return declaredSelectorWidth(*selector, context, /* warnOrientation */ true);
  if (selector->kind == SyntaxKind::BitSelect)
    return evalImpl(*selector->as<BitSelectSyntax>().expr, context);
  return WidthExpr::unknown();
}

namespace {

/// True when every packed dimension is a range this engine can reduce to a
/// width. Any number of dimensions is supported (MDA), unlike M1's old
/// single-dimension restriction.
bool hasSupportedPackedDimensions(const SyntaxList<VariableDimensionSyntax>& dimensions) {
  for (const VariableDimensionSyntax* dimension : dimensions) {
    if (!dimension || !dimension->specifier)
      return false;
    if (dimension->specifier->kind != SyntaxKind::RangeDimensionSpecifier)
      return false;
    const SelectorSyntax* selector =
        dimension->specifier->as<RangeDimensionSpecifierSyntax>().selector;
    if (!selector || !RangeSelectSyntax::isKind(selector->kind))
      return false;
  }
  return true;
}

/// Packed dimensions of the data types that spell them on the type itself.
/// Named types keep them inside the type name instead.
const SyntaxList<VariableDimensionSyntax>* packedDimensionsOf(const DataTypeSyntax& type) {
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

/// Packed selectors attached to the final identifier of a named type
/// (`byte_t [3:0]`). More than zero makes the declaration a packed array of
/// the typedef, so every selector multiplies the base width.
const SyntaxList<ElementSelectSyntax>* namedTypeSelectors(const NameSyntax& name) {
  switch (name.kind) {
    case SyntaxKind::IdentifierSelectName:
      return &name.as<IdentifierSelectNameSyntax>().selectors;
    case SyntaxKind::ScopedName:
      return namedTypeSelectors(*name.as<ScopedNameSyntax>().right);
    default:
      return nullptr;
  }
}

/// True when every named-type packed selector is a range selector this engine
/// can reduce to a width. A bit select or an indexed part-select is not a
/// packed-array dimension.
bool hasSupportedNamedSelectors(const SyntaxList<ElementSelectSyntax>& selectors) {
  for (const ElementSelectSyntax* select : selectors) {
    if (!select || !select->selector)
      return false;
    if (!RangeSelectSyntax::isKind(select->selector->kind))
      return false;
  }
  return true;
}

/// Combined width of every packed selector attached to a named type, in source
/// order (`byte_t [3:0]` -> 4, `t [N-1:0][M-1:0]` -> N*M). No selector yields
/// the scalar width 1. Constant bounds fold; a parameter expression stays
/// symbolic instead of being guessed.
WidthExpr namedSelectorWidth(const NameSyntax& name, EvalContext& context) {
  const SyntaxList<ElementSelectSyntax>* selectors = namedTypeSelectors(name);
  if (!selectors || selectors->empty())
    return WidthExpr::constant(1);
  WidthExpr total = WidthExpr::constant(1);
  for (const ElementSelectSyntax* select : *selectors) {
    if (!select || !select->selector)
      return WidthExpr::unknown();
    const WidthExpr width = declaredSelectorWidth(*select->selector, context,
                                                  /* warnOrientation */ true);
    if (width.isUnknown())
      return WidthExpr::unknown();
    total = WidthExpr::mul(std::move(total), width);
  }
  return total;
}

} // namespace

namespace {

/// Bit width of one element of an integer keyword type. `logic`/`reg`/`bit`
/// and unrecognized keywords stay at the one-bit vector base.
int64_t integerBaseWidth(const IntegerTypeSyntax& integer) {
  const std::string_view keyword = integer.keyword.valueText();
  if (keyword == "byte")
    return 8;
  if (keyword == "shortint")
    return 16;
  if (keyword == "int" || keyword == "integer")
    return 32;
  if (keyword == "longint" || keyword == "time")
    return 64;
  return 1;
}

/// Base packed layout width of an inline struct/union/enum type, without the
/// packed dimensions the type itself may declare: the struct member sum, the
/// widest union member, or the enum base type (a 32-bit int without one).
WidthExpr inlineTypeBaseWidth(const DataTypeSyntax& type, EvalContext& context) {
  if (type.kind == SyntaxKind::StructType || type.kind == SyntaxKind::UnionType) {
    const auto& record = type.as<StructUnionTypeSyntax>();
    // An unpacked struct/union is inferred with the packed width rules, but it
    // still has no packed layout to select from; the unpacked flag keeps
    // packed-style selects and whole assignments rejected.
    const bool isUnion = type.kind == SyntaxKind::UnionType;
    int64_t total = 0;
    for (auto* member : record.members) {
      if (!member || !member->type)
        return WidthExpr::unknown();
      for (auto* declarator : member->declarators) {
        if (declarator && !declarator->dimensions.empty()) {
          addM2(context.diagnostics, type, "unpacked struct/union member");
          return WidthExpr::unknown();
        }
      }
      const WidthExpr memberWidth =
          typeWidth(*member->type, context.scope, context.diagnostics);
      const std::optional<int64_t> memberBits = memberWidth.constantValue();
      if (!memberBits)
        return WidthExpr::unknown();
      if (isUnion) {
        // A packed union is as wide as its widest member, not the sum.
        total = std::max(total, *memberBits);
        continue;
      }
      const int64_t count = member->declarators.empty()
                                ? 1
                                : static_cast<int64_t>(member->declarators.size());
      int64_t product = 0;
      if (__builtin_mul_overflow(*memberBits, count, &product) ||
          __builtin_add_overflow(total, product, &total)) {
        return WidthExpr::unknown();
      }
    }
    if (total <= 0)
      return WidthExpr::unknown();
    return WidthExpr::constant(total);
  }
  if (type.kind == SyntaxKind::EnumType) {
    const auto& enumType = type.as<EnumTypeSyntax>();
    if (!enumType.baseType)
      return WidthExpr::constant(32);
    return typeWidth(*enumType.baseType, context.scope, context.diagnostics);
  }
  return WidthExpr::unknown();
}

/// Multiplies @a base by every packed dimension width in source order.
/// Unsupported dimension forms stay unresolved instead of being guessed.
WidthExpr withPackedDimensions(WidthExpr base,
                               const SyntaxList<VariableDimensionSyntax>& dimensions,
                               EvalContext& context) {
  if (base.isUnknown())
    return WidthExpr::unknown();
  for (const VariableDimensionSyntax* dimension : dimensions) {
    if (!dimension)
      return WidthExpr::unknown();
    const WidthExpr width =
        dimensionWidth(*dimension, context.scope, context.diagnostics);
    if (width.isUnknown())
      return WidthExpr::unknown();
    base = WidthExpr::mul(std::move(base), width);
  }
  return base;
}

} // namespace

std::optional<std::vector<WidthExpr>> packedTypeShape(
    const DataTypeSyntax& type, const Scope& scope,
    std::vector<Diagnostic>* diagnostics) {
  if (type.kind == SyntaxKind::NamedType) {
    // A named type with packed selectors is a packed array of the typedef:
    // every selector is a dimension and the innermost element is the typedef
    // width. A bare named type keeps its legacy unresolved shape (the
    // declaration IR owns the definition lookup).
    const std::optional<NamedTypeRef> ref = namedTypeRefOf(type);
    if (!ref || ref->selectorCount == 0)
      return std::nullopt;
    EvalContext context{scope, nullptr};
    const IbTypeInfo* info = lookupTypeInfo(ref->name, ref->package, context);
    if (!info || info->widthUnknown || info->width <= 0 || info->unpacked)
      return std::nullopt;
    const SyntaxList<ElementSelectSyntax>* selectors =
        namedTypeSelectors(*type.as<NamedTypeSyntax>().name);
    if (!selectors || !hasSupportedNamedSelectors(*selectors))
      return std::nullopt;
    std::vector<WidthExpr> shape;
    shape.reserve(selectors->size() + 1);
    for (const ElementSelectSyntax* select : *selectors) {
      WidthExpr width = declaredSelectorWidth(*select->selector, context,
                                              /* warnOrientation */ false);
      if (width.isUnknown())
        return std::nullopt;
      shape.push_back(std::move(width));
    }
    shape.push_back(WidthExpr::constant(info->width));
    return shape;
  }

  const SyntaxList<VariableDimensionSyntax>* dimensions = packedDimensionsOf(type);
  if (!dimensions || !hasSupportedPackedDimensions(*dimensions))
    return std::nullopt;

  std::vector<WidthExpr> shape;
  shape.reserve(dimensions->size() + 1);
  for (const VariableDimensionSyntax* dimension : *dimensions)
    shape.push_back(dimensionWidth(*dimension, scope, diagnostics));
  if (IntegerTypeSyntax::isKind(type.kind)) {
    shape.push_back(WidthExpr::constant(integerBaseWidth(type.as<IntegerTypeSyntax>())));
  }
  else if (type.kind == SyntaxKind::StructType || type.kind == SyntaxKind::UnionType ||
           type.kind == SyntaxKind::EnumType) {
    // An inline struct/union/enum element is as wide as its packed layout, not
    // one bit: a select of a packed array of structs must yield the layout
    // width. Diagnostics stay with typeWidth, which owns them.
    EvalContext context{scope, nullptr};
    shape.push_back(inlineTypeBaseWidth(type, context));
  }
  else {
    shape.push_back(WidthExpr::constant(1));
  }
  return shape;
}

size_t namedTypeSelectorCount(const DataTypeSyntax& type) {
  if (type.kind != SyntaxKind::NamedType)
    return 0;
  const SyntaxList<ElementSelectSyntax>* selectors =
      namedTypeSelectors(*type.as<NamedTypeSyntax>().name);
  return selectors ? selectors->size() : 0;
}

const SyntaxList<ElementSelectSyntax>* namedTypePackedSelectors(
    const DataTypeSyntax& type) {
  if (type.kind != SyntaxKind::NamedType)
    return nullptr;
  return namedTypeSelectors(*type.as<NamedTypeSyntax>().name);
}

WidthExpr typeWidth(const DataTypeSyntax& type, const Scope& scope,
                    std::vector<Diagnostic>* diagnostics) {
  if (IntegerTypeSyntax::isKind(type.kind) ||
      type.kind == SyntaxKind::ImplicitType) {
    // Every packed dimension contributes its width; the keyword's element
    // width stays as the innermost shape entry. Unsupported dimension forms
    // (an unsized `[]`, a non-range specifier) stay unresolved.
    const std::optional<std::vector<WidthExpr>> shape =
        packedTypeShape(type, scope, diagnostics);
    if (!shape)
      return WidthExpr::unknown();
    return productOfDimensions(*shape, 0);
  }
  if (type.kind == SyntaxKind::NamedType) {
    // A bare typedef is resolved from its declaration IR metadata, which knows
    // the definition, or from the module-body type table for a local typedef.
    // Only the packed selectors written here can be sized from syntax for a
    // database typedef: they turn the declaration into a packed array.
    const std::optional<NamedTypeRef> ref = namedTypeRefOf(type);
    if (!ref || !ref->valid)
      return WidthExpr::unknown();
    EvalContext context{scope, diagnostics};
    if (ref->selectorCount == 0) {
      if (ref->package.empty()) {
        if (const IbTypeInfo* local = findLocalTypeInfo(scope, ref->name)) {
          if (local->widthUnknown || local->width <= 0)
            return WidthExpr::unknown();
          return WidthExpr::constant(local->width);
        }
      }
      return WidthExpr::unknown();
    }
    const IbTypeInfo* info = lookupTypeInfo(ref->name, ref->package, context);
    if (!info || info->widthUnknown || info->width <= 0 || info->unpacked)
      return WidthExpr::unknown();
    const WidthExpr selectors =
        namedSelectorWidth(*type.as<NamedTypeSyntax>().name, context);
    if (selectors.isUnknown())
      return WidthExpr::unknown();
    return WidthExpr::mul(WidthExpr::constant(info->width), selectors);
  }
  if (type.kind == SyntaxKind::StructType || type.kind == SyntaxKind::UnionType) {
    // The inline layout width times every packed dimension of the type itself
    // (`struct packed { ... } [1:0]` is two copies of the layout).
    EvalContext context{scope, diagnostics};
    return withPackedDimensions(inlineTypeBaseWidth(type, context),
                                type.as<StructUnionTypeSyntax>().dimensions, context);
  }
  if (type.kind == SyntaxKind::EnumType) {
    EvalContext context{scope, diagnostics};
    return withPackedDimensions(inlineTypeBaseWidth(type, context),
                                type.as<EnumTypeSyntax>().dimensions, context);
  }
  if (KeywordTypeSyntax::isKind(type.kind)) {
    addM2(diagnostics, type, "non-integer keyword type");
    return WidthExpr::unknown();
  }
  return WidthExpr::unknown();
}

bool isUnsupportedDeclType(const DataTypeSyntax& type) {
  if (IntegerTypeSyntax::isKind(type.kind))
    return !hasSupportedPackedDimensions(type.as<IntegerTypeSyntax>().dimensions);
  switch (type.kind) {
    case SyntaxKind::ImplicitType:
      return !hasSupportedPackedDimensions(type.as<ImplicitTypeSyntax>().dimensions);
    case SyntaxKind::NamedType: {
      // Named types are resolved through ModuleDB (or reported as unknown); a
      // packed selector multiplies the typedef width, so only a selector form
      // the width engine cannot reduce stays unsupported.
      const SyntaxList<ElementSelectSyntax>* selectors =
          namedTypeSelectors(*type.as<NamedTypeSyntax>().name);
      return selectors && !hasSupportedNamedSelectors(*selectors);
    }
    case SyntaxKind::StructType:
    case SyntaxKind::UnionType: {
      const auto& record = type.as<StructUnionTypeSyntax>();
      if (!hasSupportedPackedDimensions(record.dimensions))
        return true;
      // Member declarator dimensions (an unpacked member array) and member
      // types the width engine cannot reduce stay fail-closed even though the
      // record itself may be unpacked.
      for (const auto* member : record.members) {
        if (!member || !member->type)
          return true;
        for (const auto* declarator : member->declarators) {
          if (declarator && !declarator->dimensions.empty())
            return true;
        }
        if (isUnsupportedDeclType(*member->type))
          return true;
      }
      return false;
    }
    case SyntaxKind::EnumType:
      return !hasSupportedPackedDimensions(type.as<EnumTypeSyntax>().dimensions);
    default:
      break;
  }
  return KeywordTypeSyntax::isKind(type.kind);
}

namespace {

std::string simpleRangeText(const RangeSelectSyntax& range, const Scope& scope) {
  if (!range.left || !range.right)
    return {};
  const WidthExpr left = evalConstant(*range.left, scope);
  const WidthExpr right = evalConstant(*range.right, scope);
  if (left.isUnknown() || right.isUnknown())
    return printCompact(*range.left) + ":" + printCompact(*range.right);
  return left.toString() + ":" + right.toString();
}

} // namespace

std::string declaredRangeText(const SyntaxList<VariableDimensionSyntax>& dimensions,
                              const Scope& scope) {
  if (dimensions.empty())
    return {};

  // Single-dimension declarations keep their historical spelling exactly;
  // indexed part-selects fall back to widthRangeText().
  if (dimensions.size() == 1) {
    const VariableDimensionSyntax* dimension = *dimensions.begin();
    if (!dimension || !dimension->specifier ||
        dimension->specifier->kind != SyntaxKind::RangeDimensionSpecifier)
      return {};
    const SelectorSyntax* selector =
        dimension->specifier->as<RangeDimensionSpecifierSyntax>().selector;
    if (!selector || selector->kind != SyntaxKind::SimpleRangeSelect)
      return {};
    return simpleRangeText(selector->as<RangeSelectSyntax>(), scope);
  }

  // Multi-dimensional packed arrays keep every dimension in source order,
  // joined the same way PortInfo.widthExpr stores IB packed arrays.
  std::string result;
  for (const VariableDimensionSyntax* dimension : dimensions) {
    if (!dimension || !dimension->specifier ||
        dimension->specifier->kind != SyntaxKind::RangeDimensionSpecifier)
      return {};
    const SelectorSyntax* selector =
        dimension->specifier->as<RangeDimensionSpecifierSyntax>().selector;
    if (!selector)
      return {};
    std::string part;
    if (selector->kind == SyntaxKind::SimpleRangeSelect)
      part = simpleRangeText(selector->as<RangeSelectSyntax>(), scope);
    else if (RangeSelectSyntax::isKind(selector->kind))
      part = printCompact(*selector);
    if (part.empty())
      return {};
    if (!result.empty())
      result += "][";
    result += part;
  }
  return result;
}

std::string declaredRangeText(const DataTypeSyntax& type, const Scope& scope) {
  const SyntaxList<VariableDimensionSyntax>* dimensions = packedDimensionsOf(type);
  if (!dimensions || dimensions->empty())
    return {};
  return declaredRangeText(*dimensions, scope);
}

std::string widthRangeText(const WidthExpr& widthBits) {
  if (widthBits.isUnknown() || widthBits.containsUnknown())
    return {};
  if (widthBits.isConstant() && widthBits.value == 1)
    return {};
  WidthExpr msb = WidthExpr::sub(widthBits, WidthExpr::constant(1));
  return printWidth(msb, 0, false, true) + ":0";
}

namespace {

// Bound arithmetic saturates so that a pathological tree cannot wrap around.
size_t saturatingAdd(size_t left, size_t right) {
  const size_t limit = kMaxWidthTextBytes + 1;
  if (left > kMaxWidthTextBytes || right > kMaxWidthTextBytes ||
      left > limit - right)
    return limit;
  return left + right;
}

} // namespace

size_t widthTextBound(const WidthExpr& width) {
  switch (width.kind) {
    case WidthExpr::Kind::Unknown:
      return 1;
    case WidthExpr::Kind::Constant:
      return 20;
    case WidthExpr::Kind::Symbol:
      return width.name.size();
    case WidthExpr::Kind::Max: {
      if (width.args.empty())
        return 1;
      // Pairing repeats the operand text once per round; a tree of n leaves
      // has ceil(log2 n) rounds and n - 1 comparisons of 13 characters.
      size_t total = 0;
      for (const auto& arg : width.args)
        total = saturatingAdd(total, widthTextBound(arg));
      total = saturatingAdd(total, width.args.size() * 16);
      size_t levels = 0;
      while ((size_t{1} << levels) < width.args.size())
        ++levels;
      if (levels >= 20 || total > (kMaxWidthTextBytes + 1) >> levels)
        return kMaxWidthTextBytes + 1;
      return total << levels;
    }
    case WidthExpr::Kind::Function: {
      size_t total = width.name.size() + 2;
      for (const auto& arg : width.args)
        total = saturatingAdd(saturatingAdd(total, widthTextBound(arg)), 2);
      return total;
    }
    default:
      break;
  }
  if (width.args.size() != 2)
    return 1;
  return saturatingAdd(
      saturatingAdd(widthTextBound(width.args[0]), widthTextBound(width.args[1])),
      5);
}

std::vector<std::string> capUnspellableWidths(std::map<std::string, WidthExpr>& widths) {
  std::vector<std::string> capped;
  for (auto& [name, width] : widths) {
    if (width.isUnknown() || widthTextBound(width) <= kMaxWidthTextBytes)
      continue;
    width = WidthExpr::unknown();
    capped.push_back(name);
  }
  return capped;
}

namespace {

/// Canonical range text of a constant packed width (`8` -> `7:0`).
std::string canonicalRangeText(int64_t width) {
  if (width <= 1)
    return {};
  return std::to_string(width - 1) + ":0";
}

/// Resolved shape of one module-body typedef definition or of a type reference
/// inside one. The layout is recorded in the same form the IB type metadata
/// uses, so `bus.field`, casts and patterns answer local types exactly like
/// database typedefs.
struct LocalTypeShape {
  bool resolved = false;
  std::string typeName;
  std::string typePackage;
  IbTypeKind kind = IbTypeKind::Unknown;
  int64_t width = 0;
  bool widthUnknown = true;
  int64_t baseWidth = 0;
  std::vector<IbTypeMemberInfo> members;
  bool unpacked = false;
  std::string canonicalName;
  std::string canonicalPackage;
  bool packedSelectorsOnUnpacked = false;
};

constexpr int MaxLocalTypeDepth = 32;

/// Resolves a type syntax in a lexical scope into the shared metadata shape.
///
/// Member layouts follow the packed width rules (struct sum, union widest,
/// repeated declarators counted) while each member keeps its own unpacked
/// flag, named type and canonical identity. Inline records get an identity
/// derived from the owning type (typedef name or inline declaration identity)
/// plus the field path, so two uses of one outer type match while separate
/// anonymous declarations stay distinct.
class TypeShapeResolver {
public:
  TypeShapeResolver(const Scope& scope, std::vector<Diagnostic>* diagnostics) :
      scope_(scope), diagnostics_(diagnostics) {}
  virtual ~TypeShapeResolver() = default;

  LocalTypeShape resolveType(const DataTypeSyntax& type, std::string_view owner,
                             std::string_view ownerCanonical,
                             std::string_view ownerPackage = {}) {
    switch (type.kind) {
      case SyntaxKind::StructType:
        return resolveRecord(type.as<StructUnionTypeSyntax>(), IbTypeKind::Struct,
                             owner, ownerCanonical, ownerPackage);
      case SyntaxKind::UnionType:
        return resolveRecord(type.as<StructUnionTypeSyntax>(), IbTypeKind::Union,
                             owner, ownerCanonical, ownerPackage);
      case SyntaxKind::EnumType:
        return resolveEnum(type.as<EnumTypeSyntax>(), owner, ownerCanonical,
                           ownerPackage);
      case SyntaxKind::NamedType:
        return resolveNamed(type.as<NamedTypeSyntax>(), owner);
      default:
        break;
    }
    if (IntegerTypeSyntax::isKind(type.kind) ||
        type.kind == SyntaxKind::ImplicitType) {
      return resolveVector(type, owner);
    }
    reportError(type.getFirstToken().location(),
                "local typedef '" + std::string(owner) +
                    "' uses an unsupported type '" + printCompact(type) + "'");
    return LocalTypeShape{};
  }

protected:
  /// Local typedef metadata for @a name; the local typedef resolver overrides
  /// this to resolve definitions lazily (with cache/cycle handling).
  virtual const IbTypeInfo* localTypeInfo(std::string_view name) {
    return scope_.findLocalTypeInfo(name);
  }
  virtual void reportError(slang::SourceLocation location, std::string message) {
    (void)location;
    (void)message;
  }

  LocalTypeShape resolveVector(const DataTypeSyntax& type, std::string_view owner) {
    LocalTypeShape result;
    result.resolved = true;
    result.kind = IbTypeKind::Integer;
    const WidthExpr width = typeWidth(type, scope_, nullptr);
    const std::optional<int64_t> bits = width.constantValue();
    if (!bits) {
      result.widthUnknown = true;
      return result;
    }
    if (*bits <= 0) {
      reportError(type.getFirstToken().location(),
                  "local typedef '" + std::string(owner) +
                      "' has no resolvable packed width");
      return LocalTypeShape{};
    }
    result.width = *bits;
    result.widthUnknown = false;
    return result;
  }

  LocalTypeShape resolveRecord(const StructUnionTypeSyntax& record,
                               IbTypeKind kind, std::string_view owner,
                               std::string_view ownerCanonical,
                               std::string_view ownerPackage) {
    LocalTypeShape result;
    result.resolved = true;
    result.kind = kind;
    result.canonicalName = std::string(ownerCanonical);
    result.canonicalPackage = std::string(ownerPackage);
    result.unpacked = record.packed.kind == parsing::TokenKind::Unknown;
    bool anyUnpacked = result.unpacked;
    bool invalidPacked = result.unpacked && !record.dimensions.empty();
    if (invalidPacked) {
      reportError(record.getFirstToken().location(),
                  "unpacked struct/union type '" + std::string(owner) +
                      "' cannot declare packed dimensions; an unpacked type has "
                      "no packed layout");
    }

    const bool isUnion = kind == IbTypeKind::Union;
    int64_t total = 0;
    bool allKnown = true;
    size_t groupIndex = 0;
    for (const auto* member : record.members) {
      if (!member || !member->type) {
        allKnown = false;
        ++groupIndex;
        continue;
      }
      std::string segment = "#" + std::to_string(groupIndex);
      for (const auto* declarator : member->declarators) {
        if (declarator && !declarator->name.isMissing() &&
            !declarator->name.valueText().empty()) {
          segment = std::string(declarator->name.valueText());
          break;
        }
      }
      std::string memberCanonical;
      if (!ownerCanonical.empty())
        memberCanonical = std::string(ownerCanonical) + "." + segment;
      const LocalTypeShape memberShape =
          resolveType(*member->type, owner, memberCanonical, ownerPackage);
      if (memberShape.unpacked)
        anyUnpacked = true;
      if (memberShape.packedSelectorsOnUnpacked)
        invalidPacked = true;
      const std::string rangeText = declaredRangeText(*member->type, scope_);
      bool unpackedMember = false;
      for (const auto* declarator : member->declarators) {
        if (declarator && !declarator->dimensions.empty()) {
          unpackedMember = true;
          break;
        }
      }
      auto appendMember = [&](const DeclaratorSyntax* declarator) {
        IbTypeMemberInfo info;
        if (declarator)
          info.name = std::string(declarator->name.valueText());
        info.width = memberShape.width;
        info.widthUnknown = memberShape.widthUnknown || unpackedMember;
        info.widthExpr = rangeText;
        if (info.widthExpr.empty() && !info.widthUnknown && info.width != 1)
          info.widthExpr = canonicalRangeText(info.width);
        info.typeName = memberShape.typeName;
        info.typePackage = memberShape.typePackage;
        info.typeKind = memberShape.kind;
        info.members = memberShape.members;
        info.unpacked = memberShape.unpacked;
        info.canonicalName = memberShape.canonicalName;
        info.canonicalPackage = memberShape.canonicalPackage;
        result.members.push_back(std::move(info));
      };
      const size_t declaratorCount = member->declarators.size();
      for (size_t index = 0; index < declaratorCount; ++index)
        appendMember(member->declarators[index]);
      if (declaratorCount == 0)
        appendMember(nullptr);
      ++groupIndex;

      if (memberShape.widthUnknown || unpackedMember || !memberShape.resolved ||
          memberShape.packedSelectorsOnUnpacked) {
        allKnown = false;
        continue;
      }
      if (isUnion) {
        total = std::max(total, memberShape.width);
        continue;
      }
      const int64_t count =
          declaratorCount == 0 ? 1 : static_cast<int64_t>(declaratorCount);
      int64_t product = 0;
      if (__builtin_mul_overflow(memberShape.width, count, &product) ||
          __builtin_add_overflow(total, product, &total)) {
        allKnown = false;
      }
    }

    result.unpacked = anyUnpacked;
    result.packedSelectorsOnUnpacked = invalidPacked;
    if (invalidPacked) {
      result.widthUnknown = true;
      return result;
    }
    // Packed dimensions on the typedef body repeat the layout; member access no
    // longer describes the whole type, so the layout is dropped.
    if (!record.dimensions.empty()) {
      result.members.clear();
      WidthExpr width = WidthExpr::constant(total);
      for (const auto* dimension : record.dimensions) {
        if (!dimension) {
          allKnown = false;
          break;
        }
        const WidthExpr dimensionBits = dimensionWidth(*dimension, scope_, nullptr);
        if (dimensionBits.isUnknown()) {
          allKnown = false;
          break;
        }
        width = WidthExpr::mul(std::move(width), dimensionBits);
      }
      const std::optional<int64_t> bits = width.constantValue();
      if (allKnown && bits && *bits > 0) {
        result.width = *bits;
        result.widthUnknown = false;
        return result;
      }
      result.widthUnknown = true;
      return result;
    }

    if (!allKnown || total <= 0) {
      result.widthUnknown = true;
      return result;
    }
    result.width = total;
    result.widthUnknown = false;
    return result;
  }

  LocalTypeShape resolveEnum(const EnumTypeSyntax& type, std::string_view owner,
                             std::string_view ownerCanonical,
                             std::string_view ownerPackage) {
    LocalTypeShape result;
    result.resolved = true;
    result.kind = IbTypeKind::Enum;
    result.canonicalName = std::string(ownerCanonical);
    result.canonicalPackage = std::string(ownerPackage);
    WidthExpr width = type.baseType ? typeWidth(*type.baseType, scope_, nullptr)
                                    : WidthExpr::constant(32);
    const std::optional<int64_t> baseBits = width.constantValue();
    for (const auto* dimension : type.dimensions) {
      if (!dimension) {
        reportError(type.getFirstToken().location(),
                    "local typedef '" + std::string(owner) +
                        "' has an unsupported enum dimension");
        return LocalTypeShape{};
      }
      const WidthExpr dimensionBits = dimensionWidth(*dimension, scope_, nullptr);
      if (dimensionBits.isUnknown())
        return result;
      width = WidthExpr::mul(std::move(width), dimensionBits);
    }
    const std::optional<int64_t> bits = width.constantValue();
    if (!bits || !baseBits || *bits <= 0) {
      // A parameter-bound enum base stays symbolic, like every other symbolic
      // width (R4a boundary): the type keeps its name and text but no numeric
      // width, and is not a definition error.
      result.widthUnknown = true;
      return result;
    }
    result.width = *bits;
    result.baseWidth = *baseBits;
    result.widthUnknown = false;
    return result;
  }

  LocalTypeShape resolveNamed(const NamedTypeSyntax& named, std::string_view owner) {
    const NamedTypeRef ref = splitNamedTypeRef(named);
    if (!ref.valid) {
      reportError(named.getFirstToken().location(),
                  "local typedef '" + std::string(owner) +
                      "' uses an unsupported named type reference");
      return LocalTypeShape{};
    }

    EvalContext context{scope_, nullptr};
    const IbTypeInfo* base = nullptr;
    if (ref.package.empty()) {
      base = localTypeInfo(ref.name);
      if (!base)
        base = lookupTypeInfo(ref.name, {}, context);
    }
    else {
      base = lookupTypeInfo(ref.name, ref.package, context);
    }
    if (!base) {
      const std::string typeText =
          ref.package.empty() ? ref.name : ref.package + "::" + ref.name;
      reportError(named.getFirstToken().location(),
                  "local typedef '" + std::string(owner) +
                      "' references unknown type '" + typeText + "'");
      return LocalTypeShape{};
    }

    LocalTypeShape result;
    result.resolved = true;
    result.typeName = base->name;
    result.typePackage = base->package;
    result.kind = base->kind;
    result.width = base->width;
    result.widthUnknown = base->widthUnknown;
    result.baseWidth = base->baseWidth;
    result.members = base->members;
    result.unpacked = base->unpacked;
    result.canonicalName = base->canonicalName;
    result.canonicalPackage = base->canonicalPackage;
    result.packedSelectorsOnUnpacked = base->packedSelectorsOnUnpacked;

    if (ref.selectorCount > 0) {
      if (base->unpacked) {
        const std::string typeText =
            ref.package.empty() ? ref.name : ref.package + "::" + ref.name;
        reportError(named.getFirstToken().location(),
                    "type '" + typeText +
                        "' is an unpacked struct/union and has no packed layout "
                        "for packed dimensions or selectors");
        result.width = 0;
        result.widthUnknown = true;
        result.members.clear();
        result.canonicalName.clear();
        result.canonicalPackage.clear();
        result.packedSelectorsOnUnpacked = true;
        return result;
      }
      // A packed selector declares a packed array of the typedef: every selector
      // multiplies the base width. The element layout stays available for a
      // selected element's member access, while the canonical identity is the
      // anonymous packed array shape rather than the base typedef.
      result.canonicalName.clear();
      result.canonicalPackage.clear();
      const WidthExpr selectors = namedSelectorWidth(*named.name, context);
      if (selectors.isUnknown() || result.widthUnknown) {
        result.widthUnknown = true;
        return result;
      }
      const WidthExpr product = WidthExpr::mul(WidthExpr::constant(result.width),
                                               selectors);
      const std::optional<int64_t> bits = product.constantValue();
      if (!bits || *bits <= 0) {
        result.widthUnknown = true;
        return result;
      }
      result.width = *bits;
      result.widthUnknown = false;
    }
    return result;
  }

  const Scope& scope_;
  std::vector<Diagnostic>* diagnostics_;
};

/// Resolves the module-body typedef table of one module into `IbTypeInfo`
/// entries and reports every definition that cannot be represented.
///
/// Resolution is eager and cached on the module scope: every definition is
/// checked once even when never used, and a failed definition is stored with
/// `widthUnknown` so a same-named IB typedef can never be substituted for it.
class LocalTypeResolver final : public TypeShapeResolver {
public:
  LocalTypeResolver(Scope& moduleScope, std::vector<Diagnostic>& diagnostics) :
      TypeShapeResolver(moduleScope, &diagnostics), moduleScope_(moduleScope) {}

  void resolveAll() {
    for (const auto& declaration : moduleScope_.localTypedefs())
      (void)resolveLocal(declaration.name);
  }

protected:
  const IbTypeInfo* localTypeInfo(std::string_view name) override {
    return resolveLocal(name);
  }

  void reportError(slang::SourceLocation location, std::string message) override {
    const std::string key =
        std::to_string(location.valid() ? location.offset() : 0) + ":" + message;
    if (!reported_.insert(key).second)
      return;
    diagnostics_->push_back(Diagnostic::error(
        "mhdl::infer.unknown-type", std::move(message), location));
  }

private:
  /// Canonical identity of module-local typedef @a name.
  std::string localCanonicalName(std::string_view name) const {
    if (moduleScope_.moduleName().empty())
      return std::string(name);
    return "module:" + moduleScope_.moduleName() + "::" + std::string(name);
  }

  const IbTypeInfo* resolveLocal(std::string_view name) {
    if (const IbTypeInfo* cached = moduleScope_.findLocalTypeInfo(name))
      return cached;
    const LocalTypedefIR* declaration = moduleScope_.findLocalTypedef(name);
    if (!declaration)
      return nullptr;
    if (!resolving_.insert(declaration->name).second) {
      reportError(declaration->location,
                  "local typedef '" + declaration->name +
                      "' is recursive or self-referential");
      return store(declaration->name, LocalTypeShape{});
    }
    if (++depth_ > MaxLocalTypeDepth) {
      reportError(declaration->location,
                  "local typedef '" + declaration->name +
                      "' exceeds the maximum type nesting depth");
      --depth_;
      resolving_.erase(declaration->name);
      return store(declaration->name, LocalTypeShape{});
    }

    const bool isAlias = declaration->syntax->type &&
                         declaration->syntax->type->kind == SyntaxKind::NamedType;
    // A local unpacked type is nominal per declaring module: two modules may
    // each define `frame_t` with a different layout, so a bare spelling is not
    // an identity. Packed local typedefs keep the historical bare identity
    // (they stay structurally compatible with an IB typedef of the same name).
    const DataTypeSyntax& bodyType = *declaration->syntax->type;
    const bool unpackedRecord =
        !isAlias &&
        (bodyType.kind == SyntaxKind::StructType ||
         bodyType.kind == SyntaxKind::UnionType) &&
        bodyType.as<StructUnionTypeSyntax>().packed.kind ==
            parsing::TokenKind::Unknown;
    const std::string ownerCanonical =
        unpackedRecord ? localCanonicalName(declaration->name)
                       : std::string(declaration->name);
    LocalTypeShape shape =
        resolveType(bodyType, declaration->name, ownerCanonical, {});
    // Trailing typedef dimensions declare an unpacked array, whose storage shape
    // is not a packed width. The declaration IR keeps such dimensions verbatim;
    // the type itself has no packed layout to answer member/width queries.
    if (!declaration->syntax->dimensions.empty()) {
      reportError(declaration->location,
                  "local typedef '" + declaration->name +
                      "' declares an unpacked array; only packed types are "
                      "supported");
      shape = LocalTypeShape{};
    }
    else if (shape.unpacked && !isAlias) {
      // A nominal unpacked definition warns once; an alias to an already
      // defined unpacked type keeps the same canonical identity and stays
      // silent so alias and base never produce duplicate warnings.
      diagnostics_->push_back(Diagnostic::warning(
          "mhdl::infer.unpacked-type",
          "unpacked struct/union type '" + declaration->name +
              "' is supported with packed-rule width inference; use a packed "
              "struct/union type instead",
          declaration->location));
    }

    --depth_;
    resolving_.erase(declaration->name);
    return store(declaration->name, std::move(shape));
  }

  const IbTypeInfo* store(std::string_view name, LocalTypeShape shape) {
    IbTypeInfo info;
    info.name = std::string(name);
    info.kind = shape.kind;
    info.width = shape.width;
    info.widthUnknown = shape.widthUnknown;
    if (!info.widthUnknown && info.width > 0)
      info.widthExpr = canonicalRangeText(info.width);
    info.baseWidth = shape.baseWidth;
    info.members = std::move(shape.members);
    info.unpacked = shape.unpacked;
    info.canonicalName =
        shape.canonicalName.empty() ? info.name : shape.canonicalName;
    info.canonicalPackage = shape.canonicalPackage;
    info.packedSelectorsOnUnpacked = shape.packedSelectorsOnUnpacked;
    moduleScope_.setLocalTypeInfo(info.name, std::move(info));
    return moduleScope_.findLocalTypeInfo(name);
  }

  Scope& moduleScope_;
  std::set<std::string> resolving_;
  std::set<std::string> reported_;
  int depth_ = 0;
};

} // namespace

void resolveLocalTypedefs(Scope& moduleScope,
                          std::vector<Diagnostic>& diagnostics) {
  LocalTypeResolver resolver(moduleScope, diagnostics);
  resolver.resolveAll();
}

namespace {

class DeclaredTypeResolver final : public TypeShapeResolver {
public:
  explicit DeclaredTypeResolver(const Scope& scope) :
      TypeShapeResolver(scope, nullptr) {}
};

} // namespace

TypeDescriptor describeDeclaredType(const DataTypeSyntax& type,
                                    const Scope& scope) {
  TypeDescriptor result;
  if (type.kind == SyntaxKind::StructType || type.kind == SyntaxKind::UnionType ||
      type.kind == SyntaxKind::EnumType) {
    result.isTyped = true;
    const std::string identity = inlineTypeIdentity(type);
    DeclaredTypeResolver resolver(scope);
    LocalTypeShape shape = resolver.resolveType(type, {}, identity, {});
    result.resolved = shape.resolved;
    result.kind = shape.kind;
    result.width = shape.width;
    result.widthUnknown = shape.widthUnknown;
    result.members = std::move(shape.members);
    result.unpacked = shape.unpacked;
    result.canonicalName = shape.canonicalName.empty() ? identity : shape.canonicalName;
    result.canonicalPackage = shape.canonicalPackage;
    result.packedSelectorsOnUnpacked = shape.packedSelectorsOnUnpacked;
    return result;
  }
  if (type.kind != SyntaxKind::NamedType)
    return result;

  result.isTyped = true;
  DeclaredTypeResolver resolver(scope);
  LocalTypeShape shape = resolver.resolveType(type, {}, {}, {});
  result.resolved = shape.resolved;
  result.kind = shape.kind;
  result.width = shape.width;
  result.widthUnknown = shape.widthUnknown;
  result.members = std::move(shape.members);
  result.unpacked = shape.unpacked;
  result.canonicalName = shape.canonicalName;
  result.canonicalPackage = shape.canonicalPackage;
  result.packedSelectorsOnUnpacked = shape.packedSelectorsOnUnpacked;
  const std::optional<NamedTypeRef> ref = namedTypeRefOf(type);
  if (ref) {
    result.typeName = shape.typeName.empty() ? ref->name : shape.typeName;
    result.typePackage =
        shape.typePackage.empty() ? ref->package : shape.typePackage;
  }
  return result;
}

std::string inlineTypeIdentity(const SyntaxNode& node) {
  const slang::SourceLocation location = node.getFirstToken().location();
  if (!location.valid())
    return "#inline";
  return "#inline:" + std::to_string(location.buffer().getId()) + ":" +
         std::to_string(location.offset());
}

const IbTypeInfo* findLocalTypeInfo(const Scope& scope, std::string_view name) {
  return scope.findLocalTypeInfo(name);
}

bool referencesParam(const WidthExpr& value, const ParamEnv& params) {
  if (value.kind == WidthExpr::Kind::Symbol)
    return params.find(value.name) != nullptr;
  for (const auto& arg : value.args) {
    if (referencesParam(arg, params))
      return true;
  }
  return false;
}

namespace {

void flattenMaxOperands(const WidthExpr& value,
                        std::vector<WidthExpr>& operands) {
  if (value.kind == WidthExpr::Kind::Max) {
    for (const auto& arg : value.args)
      flattenMaxOperands(arg, operands);
    return;
  }
  operands.push_back(value);
}

WidthExpr reduceMaxValue(const WidthExpr& value, const ParamEnv& params) {
  if (value.args.empty())
    return value;
  WidthExpr result = value;
  for (auto& arg : result.args)
    arg = reduceMaxValue(arg, params);
  if (result.kind != WidthExpr::Kind::Max) {
    // A reduced child may expose a foldable binary node (`(8*(W+1)-1)+1`).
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
      default:
        break;
    }
    return result;
  }

  std::vector<WidthExpr> operands;
  for (const auto& arg : result.args)
    flattenMaxOperands(arg, operands);
  const WidthExpr* best = nullptr;
  int64_t bestValue = 0;
  bool bestDependent = false;
  for (const auto& operand : operands) {
    const std::optional<int64_t> value =
        params.substitute(operand).constantValue();
    if (!value)
      return result;
    const bool dependent = params.dependsOnOverride(operand);
    if (!best) {
      best = &operand;
      bestValue = *value;
      bestDependent = dependent;
      continue;
    }
    // An override-dependent candidate must not be replaced by a concrete one:
    // the override can make the parameterized branch wider (or narrower), so
    // keep the parameterized spelling instead of a default-derived constant.
    if (dependent != bestDependent) {
      if (dependent) {
        best = &operand;
        bestValue = *value;
        bestDependent = dependent;
      }
      continue;
    }
    if (dependent) {
      // Two distinct override-dependent candidates cannot be ranked by their
      // default-folded values; keep the original symbolic max.
      if (operand != *best)
        return result;
      continue;
    }
    if (*value > bestValue) {
      best = &operand;
      bestValue = *value;
      bestDependent = dependent;
    }
    else if (*value == bestValue && referencesParam(operand, params)) {
      best = &operand;
      bestValue = *value;
      bestDependent = dependent;
    }
  }
  return best ? *best : result;
}

/// Spells @a value using the symbolic spellings recorded in @a env, selecting
/// the widest Max operand with the same policy as reduceMaxValue(). Returns
/// nullopt when a symbol has no spelling (fail closed).
std::optional<WidthExpr> spellExprForEnv(const WidthExpr& value,
                                         const ParamEnv& env, int depth) {
  constexpr int MaxSpellDepth = 32;
  if (depth > MaxSpellDepth)
    return std::nullopt;
  if (value.kind == WidthExpr::Kind::Constant ||
      value.kind == WidthExpr::Kind::Unknown)
    return value;
  if (value.kind == WidthExpr::Kind::Symbol) {
    const WidthExpr* spelling = env.findSpelling(value.name);
    if (!spelling)
      return std::nullopt;
    if (*spelling == value)
      return value;
    return spellExprForEnv(*spelling, env, depth + 1);
  }
  if (value.kind == WidthExpr::Kind::Max) {
    std::vector<WidthExpr> operands;
    flattenMaxOperands(value, operands);
    // When two distinct override-dependent operands cannot be ranked, keep the
    // canonical max over every spelled operand instead of failing closed. This
    // replaces a genvar with its iteration spelling while parameters stay
    // symbolic, so the emitted ternary range is legal at module scope.
    const auto spellAllOperands = [&]() -> std::optional<WidthExpr> {
      std::optional<WidthExpr> spelled;
      for (const auto& operand : operands) {
        std::optional<WidthExpr> item = spellExprForEnv(operand, env, depth + 1);
        if (!item)
          return std::nullopt;
        if (!spelled)
          spelled = std::move(*item);
        else
          spelled = WidthExpr::max(std::move(*spelled), std::move(*item));
      }
      return spelled;
    };
    const WidthExpr* best = nullptr;
    int64_t bestValue = 0;
    bool bestDependent = false;
    for (const auto& operand : operands) {
      const std::optional<int64_t> numeric =
          env.substitute(operand).constantValue();
      if (!numeric)
        return std::nullopt;
      const bool dependent = env.dependsOnOverride(operand);
      if (!best) {
        best = &operand;
        bestValue = *numeric;
        bestDependent = dependent;
        continue;
      }
      // Keep the override-dependent operand over a concrete default, matching
      // reduceMaxValue() and joinWidth().
      if (dependent != bestDependent) {
        if (dependent) {
          best = &operand;
          bestValue = *numeric;
          bestDependent = dependent;
        }
        continue;
      }
      if (dependent) {
        // Two distinct override-dependent candidates cannot be ranked by their
        // default-folded values; keep the canonical max of their symbolic
        // spellings instead of selecting a default-derived winner.
        if (operand != *best)
          return spellAllOperands();
        continue;
      }
      if (*numeric > bestValue) {
        best = &operand;
        bestValue = *numeric;
        bestDependent = dependent;
      }
      else if (*numeric == bestValue && referencesParam(operand, env)) {
        best = &operand;
        bestValue = *numeric;
        bestDependent = dependent;
      }
    }
    if (!best)
      return std::nullopt;
    return spellExprForEnv(*best, env, depth + 1);
  }
  if (value.args.empty())
    return value;
  std::vector<WidthExpr> args;
  args.reserve(value.args.size());
  for (const auto& arg : value.args) {
    std::optional<WidthExpr> spelled = spellExprForEnv(arg, env, depth + 1);
    if (!spelled)
      return std::nullopt;
    args.push_back(std::move(*spelled));
  }
  switch (value.kind) {
    case WidthExpr::Kind::Add:
    case WidthExpr::Kind::Sub:
    case WidthExpr::Kind::Mul:
    case WidthExpr::Kind::Div:
    case WidthExpr::Kind::Mod:
    case WidthExpr::Kind::Power:
      if (args.size() == 2)
        return WidthExpr::binary(value.kind, std::move(args[0]),
                                 std::move(args[1]));
      break;
    case WidthExpr::Kind::Function:
      return WidthExpr::function(value.name, std::move(args));
    default:
      break;
  }
  WidthExpr result = value;
  result.args = std::move(args);
  return result;
}

} // namespace

namespace {

/// Width placeholder for a genvar-bearing expression that has no spelling.
///
/// `WidthExpr::max` treats Unknown as the bottom element and drops it, so the
/// poison node is built explicitly: the result still carries the symbolic
/// width for diagnostics, contains an Unknown so `widthRangeText` returns an
/// empty range, and can never be emitted with a genvar name.
WidthExpr unresolvedGenvarWidth(const WidthExpr& reduced) {
  if (reduced.isUnknown() || reduced.containsUnknown())
    return reduced;
  WidthExpr result;
  result.kind = WidthExpr::Kind::Max;
  result.args.push_back(reduced);
  result.args.push_back(WidthExpr::unknown());
  return result;
}

} // namespace

WidthExpr reduceMaxWithParams(const WidthExpr& value, const ParamEnv& params,
                              const GenvarEnvs* genvarEnvs) {
  const WidthExpr reduced = reduceMaxValue(value, params);
  bool hasGenvar = params.dependsOnGenvar(reduced);
  if (!hasGenvar && genvarEnvs) {
    for (const ParamEnv& env : *genvarEnvs) {
      if (env.dependsOnGenvar(reduced)) {
        hasGenvar = true;
        break;
      }
    }
  }
  const auto failClosed = [&]() {
    return hasGenvar ? unresolvedGenvarWidth(reduced) : reduced;
  };
  if (!reduced.containsMax() && !hasGenvar)
    return reduced;
  if (!genvarEnvs || genvarEnvs->empty())
    return failClosed();

  std::optional<int64_t> best;
  const ParamEnv* bestEnv = nullptr;
  for (const ParamEnv& env : *genvarEnvs) {
    // Substitute the iteration's genvar and parameter bindings before
    // reducing: reduceMaxValue keeps the unsubstituted spelling on ties, so a
    // single iteration would otherwise never yield a constant.
    const WidthExpr candidate = reduceMaxValue(env.substitute(value), env);
    const std::optional<int64_t> bits = candidate.constantValue();
    if (!bits)
      return failClosed();
    if (!best || *bits > *best) {
      best = *bits;
      bestEnv = &env;
    }
  }
  if (!bestEnv)
    return failClosed();
  // Keep the selected iteration's symbolic spelling instead of freezing a
  // default-derived constant. A spelled max still reaches widthRangeText as a
  // constant ternary; only unknown nodes have no range representation. If no
  // spelling can be formed (an unbound or unsupported loop header, or a
  // genvar with no iteration environments), fail closed with an unknown node:
  // a width range must never contain a genvar name.
  if (std::optional<WidthExpr> spelled = spellExprForEnv(value, *bestEnv, 0);
      spelled && !spelled->containsUnknown() && !spelled->isUnknown())
    return std::move(*spelled);
  return failClosed();
}

} // namespace mhdlc::infer
