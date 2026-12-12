#include "mhdlc/infer/width.hh"

#include <algorithm>
#include <cctype>
#include <iterator>
#include <limits>
#include <optional>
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

struct EvalContext {
  const Scope& scope;
  std::vector<Diagnostic>* diagnostics = nullptr;
  int depth = 0;
};

WidthExpr evalImpl(const ExpressionSyntax& expr, EvalContext& context);
WidthExpr widthImpl(const ExpressionSyntax& expr, EvalContext& context);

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

/// Packed shape of the base of an element-select chain. Declared module
/// signals and locals come from their type; an undeclared base uses the shape
/// inferred from all of its select chains.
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
  const DataTypeSyntax* type = kind == NameClass::Local
                                   ? context.scope.localType(name)
                                   : context.scope.signalType(name);
  if (!type)
    return std::nullopt;
  return packedTypeShape(*type, context.scope, context.diagnostics);
}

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

WidthExpr evalImpl(const ExpressionSyntax& expr, EvalContext& context) {
  if (context.depth > MaxEvalDepth)
    return WidthExpr::unknown();
  ++context.depth;
  struct Guard {
    int& depth;
    ~Guard() { --depth; }
  } guard{context.depth};

  if (expr.kind == SyntaxKind::IdentifierSelectName) {
    return WidthExpr::unknown();
  }
  if (expr.kind == SyntaxKind::ScopedName) {
    auto& scoped = expr.as<ScopedNameSyntax>();
    if (scoped.separator.kind == parsing::TokenKind::Dot)
      addM2(context.diagnostics, expr, "struct member access");
    else
      addM2(context.diagnostics, expr, "package/scope reference");
    return WidthExpr::unknown();
  }

  if (BinaryExpressionSyntax::isKind(expr.kind)) {
    auto& binary = expr.as<BinaryExpressionSyntax>();
    if (isAssignmentKind(expr.kind))
      return evalImpl(*binary.right, context);
    if (auto kind = valueBinaryKind(expr.kind)) {
      return WidthExpr::binary(*kind, evalImpl(*binary.left, context),
                               evalImpl(*binary.right, context));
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
        return WidthExpr::function("$clog2", {std::move(value)});
      }
      return WidthExpr::unknown();
    }
    case SyntaxKind::CastExpression:
      addM2(context.diagnostics, expr, "cast");
      return WidthExpr::unknown();
    case SyntaxKind::SignedCastExpression:
      addM2(context.diagnostics, expr, "cast");
      return WidthExpr::unknown();
    case SyntaxKind::MemberAccessExpression:
      addM2(context.diagnostics, expr, "struct member access");
      return WidthExpr::unknown();
    default:
      return WidthExpr::unknown();
  }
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
      return WidthExpr::max(widthImpl(*binary.left, context),
                            widthImpl(*binary.right, context));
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
      if (scoped.separator.kind == parsing::TokenKind::Dot)
        addM2(context.diagnostics, expr, "struct member access");
      else
        addM2(context.diagnostics, expr, "package/scope reference");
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
      return WidthExpr::max(widthImpl(*conditional.left, context),
                            widthImpl(*conditional.right, context));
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
    case SyntaxKind::CastExpression:
      addM2(context.diagnostics, expr, "cast");
      return WidthExpr::unknown();
    case SyntaxKind::SignedCastExpression:
      addM2(context.diagnostics, expr, "cast");
      return WidthExpr::unknown();
    case SyntaxKind::MemberAccessExpression:
      addM2(context.diagnostics, expr, "struct member access");
      return WidthExpr::unknown();
    case SyntaxKind::AssignmentPatternExpression:
      addM2(context.diagnostics, expr, "aggregate literal");
      return WidthExpr::unknown();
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

  bool allConstants = true;
  int64_t widest = 0;
  for (const auto& arg : args) {
    if (!arg.isConstant()) {
      allConstants = false;
      break;
    }
    widest = std::max(widest, arg.value);
  }
  if (allConstants)
    return constant(widest);

  WidthExpr result;
  result.kind = Kind::Max;
  result.args = std::move(args);
  return result;
}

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

std::string printWidth(const WidthExpr& expr, int parentPrecedence, bool isRight) {
  switch (expr.kind) {
    case WidthExpr::Kind::Unknown:
      return "?";
    case WidthExpr::Kind::Constant:
      return std::to_string(expr.value);
    case WidthExpr::Kind::Symbol:
      return expr.name;
    case WidthExpr::Kind::Max: {
      std::string result = "max(";
      for (size_t i = 0; i < expr.args.size(); ++i) {
        if (i)
          result += ", ";
        result += printWidth(expr.args[i], 0, false);
      }
      result += ")";
      return result;
    }
    case WidthExpr::Kind::Function: {
      std::string result = expr.name + "(";
      for (size_t i = 0; i < expr.args.size(); ++i) {
        if (i)
          result += ", ";
        result += printWidth(expr.args[i], 0, false);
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
          printWidth(expr.args[0], prec, false);
      std::string right =
          printWidth(expr.args[1], prec, true);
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
  return widthImpl(expr, context);
}

WidthExpr inferWidth(const ExpressionSyntax& expr, const Scope& scope,
                     std::vector<Diagnostic>& diagnostics) {
  EvalContext context{scope, &diagnostics};
  return widthImpl(expr, context);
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
/// (`byte_t [3:0]`). More than zero makes the declaration a packed array.
size_t namedSelectorCount(const NameSyntax& name) {
  switch (name.kind) {
    case SyntaxKind::IdentifierSelectName:
      return name.as<IdentifierSelectNameSyntax>().selectors.size();
    case SyntaxKind::ScopedName:
      return namedSelectorCount(*name.as<ScopedNameSyntax>().right);
    default:
      return 0;
  }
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

} // namespace

std::optional<std::vector<WidthExpr>> packedTypeShape(
    const DataTypeSyntax& type, const Scope& scope,
    std::vector<Diagnostic>* diagnostics) {
  const SyntaxList<VariableDimensionSyntax>* dimensions = packedDimensionsOf(type);
  if (!dimensions || !hasSupportedPackedDimensions(*dimensions))
    return std::nullopt;

  std::vector<WidthExpr> shape;
  shape.reserve(dimensions->size() + 1);
  for (const VariableDimensionSyntax* dimension : *dimensions)
    shape.push_back(dimensionWidth(*dimension, scope, diagnostics));
  if (IntegerTypeSyntax::isKind(type.kind))
    shape.push_back(WidthExpr::constant(integerBaseWidth(type.as<IntegerTypeSyntax>())));
  else
    shape.push_back(WidthExpr::constant(1));
  return shape;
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
    // Named typedefs are resolved against ModuleDB when the declaration IR is
    // built; their width is not recoverable from syntax alone.
    return WidthExpr::unknown();
  }
  if (type.kind == SyntaxKind::StructType || type.kind == SyntaxKind::UnionType) {
    const auto& record = type.as<StructUnionTypeSyntax>();
    if (!record.dimensions.empty() ||
        record.packed.kind == parsing::TokenKind::Unknown) {
      addM2(diagnostics, type, "unpacked/multi-dimensional struct or union type");
      return WidthExpr::unknown();
    }
    const bool isUnion = type.kind == SyntaxKind::UnionType;
    int64_t total = 0;
    for (auto* member : record.members) {
      if (!member || !member->type)
        return WidthExpr::unknown();
      for (auto* declarator : member->declarators) {
        if (declarator && !declarator->dimensions.empty()) {
          addM2(diagnostics, type, "unpacked struct/union member");
          return WidthExpr::unknown();
        }
      }
      const WidthExpr memberWidth = typeWidth(*member->type, scope, diagnostics);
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
    if (!enumType.dimensions.empty()) {
      addM2(diagnostics, type, "multi-dimensional enum type");
      return WidthExpr::unknown();
    }
    // An enum without an explicit base type is a 32-bit int.
    if (!enumType.baseType)
      return WidthExpr::constant(32);
    return typeWidth(*enumType.baseType, scope, diagnostics);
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
    case SyntaxKind::NamedType:
      // Named types are resolved through ModuleDB (or reported as unknown);
      // only a packed selector on the type name stays out of M2 scope.
      return namedSelectorCount(*type.as<NamedTypeSyntax>().name) > 0;
    case SyntaxKind::StructType:
    case SyntaxKind::UnionType: {
      const auto& record = type.as<StructUnionTypeSyntax>();
      return !record.dimensions.empty() ||
             record.packed.kind == parsing::TokenKind::Unknown;
    }
    case SyntaxKind::EnumType:
      return !type.as<EnumTypeSyntax>().dimensions.empty();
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
  if (widthBits.isUnknown())
    return {};
  if (widthBits.containsMax())
    return {};
  if (widthBits.isConstant() && widthBits.value == 1)
    return {};
  WidthExpr msb = WidthExpr::sub(widthBits, WidthExpr::constant(1));
  return msb.toString() + ":0";
}

} // namespace mhdlc::infer
