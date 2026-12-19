#include "mhdlc/infer/type_oracle.hh"

#include <algorithm>
#include <cmath>
#include <exception>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "slang/ast/ASTVisitor.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/expressions/AssignmentExpressions.h"
#include "slang/ast/expressions/MiscExpressions.h"
#include "slang/ast/expressions/Operator.h"
#include "slang/ast/expressions/OperatorExpressions.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/ast/symbols/ValueSymbol.h"
#include "slang/ast/types/Type.h"
#include "slang/diagnostics/Diagnostics.h"
#include "slang/numeric/ConstantValue.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/text/SourceManager.h"
#include "slang/util/Bag.h"

namespace mhdlc::infer {
namespace {

using namespace slang;

/// mhdlc gives unsized arithmetic expressions the integer default width. This
/// is what makes `assign o = a + b;` (no declarations) infer 32 bits while a
/// sink-only clock/reset stays at the legacy 1-bit default.
constexpr int64_t MhdlcIntegerWidth = 32;

std::string rangeOf(const WidthExpr& width) {
  if (width.isUnknown())
    return {};
  if (width.isConstant() && width.value == 1)
    return {};
  // widthRangeText returns empty for symbolic max joins, which cannot be
  // expressed as an SV range; the caller feeds a scalar placeholder instead.
  return widthRangeText(width);
}

std::string tentativeText(const TentativeDecl& decl) {
  if (!decl.packedDimsText.empty())
    return "  logic " + decl.packedDimsText + " " + decl.name + ";\n";
  const std::string range = rangeOf(decl.width);
  if (range.empty())
    return "  logic " + decl.name + ";\n";
  return "  logic [" + range + "] " + decl.name + ";\n";
}

/// Result of inspecting the shape of an elaborated RHS expression.
struct ExpressionShape {
  /// True when the expression contains an arithmetic or bitwise binary op.
  bool arithmetic = false;
  /// True when the expression contains an arithmetic (not just bitwise) op,
  /// which is what takes the mhdlc integer default.
  bool integerDefault = false;
  /// True when every leaf operand is still width-unresolved.
  bool allUnresolved = true;
  /// True when at least one unresolved signal is referenced.
  bool sawUnresolvedSignal = false;
  /// Unresolved signal names referenced by the expression.
  std::set<std::string> operands;
};

bool isModuleSignal(const ast::Symbol& symbol, const ast::Scope& moduleScope) {
  return symbol.getParentScope() == &moduleScope;
}

ExpressionShape analyzeExpression(const ast::Expression& expr,
                                  const std::set<std::string>& unresolved,
                                  const ast::Scope& moduleScope) {
  ExpressionShape shape;
  switch (expr.kind) {
    case ast::ExpressionKind::NamedValue: {
      const auto& named = expr.as<ast::NamedValueExpression>();
      const std::string name(named.symbol.name);
      if (isModuleSignal(named.symbol, moduleScope) && unresolved.contains(name)) {
        shape.sawUnresolvedSignal = true;
        shape.operands.insert(name);
      }
      else {
        shape.allUnresolved = false;
      }
      return shape;
    }
    case ast::ExpressionKind::BinaryOp: {
      const auto& binary = expr.as<ast::BinaryExpression>();
      const bool arithmetic = ast::OpInfo::isArithmetic(binary.op);
      if (!arithmetic && !ast::OpInfo::isBitwise(binary.op)) {
        shape.allUnresolved = false;
        return shape;
      }
      shape.arithmetic = true;
      shape.integerDefault = arithmetic;
      ExpressionShape left =
          analyzeExpression(binary.left(), unresolved, moduleScope);
      ExpressionShape right =
          analyzeExpression(binary.right(), unresolved, moduleScope);
      shape.allUnresolved = left.allUnresolved && right.allUnresolved;
      shape.sawUnresolvedSignal =
          left.sawUnresolvedSignal || right.sawUnresolvedSignal;
      shape.integerDefault = shape.integerDefault || left.integerDefault ||
                             right.integerDefault;
      shape.operands = std::move(left.operands);
      shape.operands.insert(right.operands.begin(), right.operands.end());
      return shape;
    }
    case ast::ExpressionKind::UnaryOp: {
      const auto& unary = expr.as<ast::UnaryExpression>();
      switch (unary.op) {
        case ast::UnaryOperator::BitwiseNot:
        case ast::UnaryOperator::Plus:
        case ast::UnaryOperator::Minus:
          return analyzeExpression(unary.operand(), unresolved, moduleScope);
        default:
          shape.allUnresolved = false;
          return shape;
      }
    }
    case ast::ExpressionKind::Conversion: {
      // Implicit context conversions wrap the original expression; keep
      // looking through them so operand structure is preserved. Explicit
      // casts fix the width and terminate the analysis.
      const auto& conversion = expr.as<ast::ConversionExpression>();
      if (!conversion.isImplicit()) {
        shape.allUnresolved = false;
        return shape;
      }
      return analyzeExpression(conversion.operand(), unresolved, moduleScope);
    }
    default:
      shape.allUnresolved = false;
      return shape;
  }
}

/// Collects the module-level nets assigned by @a expr.
void collectTargets(const ast::Expression& expr, const std::set<std::string>& wanted,
                    const ast::Scope& moduleScope, std::vector<std::string>& targets) {
  if (const ast::Symbol* symbol = expr.getSymbolReference()) {
    if (isModuleSignal(*symbol, moduleScope) &&
        wanted.contains(std::string(symbol->name))) {
      targets.push_back(std::string(symbol->name));
    }
    return;
  }
  if (expr.kind == ast::ExpressionKind::Concatenation) {
    for (const ast::Expression* operand :
         expr.as<ast::ConcatenationExpression>().operands()) {
      if (operand)
        collectTargets(*operand, wanted, moduleScope, targets);
    }
  }
}

/// Walks the elaborated module and turns assignment expression types into
/// width evidence. This is the part of the oracle that is not tautological:
/// declared member widths are only the tentative seed, while the expression
/// widths (and the mhdlc unsized-arithmetic default) determine the result.
class EvidenceVisitor final
    : public ast::ASTVisitor<EvidenceVisitor,
                             ast::VisitFlags::Statements | ast::VisitFlags::Expressions> {
public:
  EvidenceVisitor(std::map<std::string, int64_t>& widths,
                  const std::set<std::string>& wanted,
                  const std::set<std::string>& unresolved,
                  const ast::Scope& moduleScope, size_t& evidenceCount) :
      widths_(widths), wanted_(wanted), unresolved_(unresolved),
      moduleScope_(moduleScope), evidenceCount_(evidenceCount) {}

  void handle(const ast::AssignmentExpression& expr) {
    // Use the self-determined effective width: the assignment context would
    // otherwise clamp the RHS to the (tentative) LHS width and hide wider
    // operands such as `assign o = i;` with an 8-bit i.
    const std::optional<bitwidth_t> effective =
        expr.right().getEffectiveWidth();
    const int64_t rhsBits = effective
                                ? static_cast<int64_t>(*effective)
                                : static_cast<int64_t>(expr.right().type->getBitWidth());
    std::vector<std::string> targets;
    collectTargets(expr.left(), wanted_, moduleScope_, targets);

    const ExpressionShape shape =
        analyzeExpression(expr.right(), unresolved_, moduleScope_);
    int64_t evidence = rhsBits;
    if (shape.integerDefault && shape.allUnresolved && shape.sawUnresolvedSignal)
      evidence = std::max(evidence, MhdlcIntegerWidth);

    bool recorded = false;
    for (const auto& target : targets) {
      auto it = widths_.find(target);
      if (it != widths_.end() && evidence > it->second) {
        it->second = evidence;
        recorded = true;
      }
    }
    // Context-determined arithmetic widens unresolved operands to the
    // expression width, even when the assignment target itself is explicitly
    // declared (and therefore not part of the tentative set).
    if (shape.arithmetic) {
      for (const auto& operand : shape.operands) {
        auto it = widths_.find(operand);
        if (it != widths_.end() && evidence > it->second) {
          it->second = evidence;
          recorded = true;
        }
      }
    }
    if (recorded)
      ++evidenceCount_;
    visitDefault(expr);
  }

private:
  std::map<std::string, int64_t>& widths_;
  const std::set<std::string>& wanted_;
  const std::set<std::string>& unresolved_;
  const ast::Scope& moduleScope_;
  size_t& evidenceCount_;
};

std::string sourceLineText(const SourceManager& sourceManager,
                           SourceLocation location) {
  std::string line(sourceManager.getSourceLine(location));
  const size_t first = line.find_first_not_of(" \t\r\n");
  if (first == std::string::npos)
    return {};
  const size_t last = line.find_last_not_of(" \t\r\n");
  return line.substr(first, last - first + 1);
}

OracleResult elaborate(std::string_view text, const std::vector<std::string>& names,
                       const std::set<std::string>& unresolved) {
  OracleResult result;

  auto sourceManager = std::make_shared<SourceManager>();
  auto tree = syntax::SyntaxTree::fromFileInMemory(text, *sourceManager,
                                                   "mhdlc_oracle.sv");
  if (!tree) {
    result.error = "failed to create syntax tree";
    return result;
  }

  for (const auto& diagnostic : tree->diagnostics()) {
    if (diagnostic.isError()) {
      result.error = std::string(toString(diagnostic.code));
      result.context = sourceLineText(*sourceManager, diagnostic.location);
      return result;
    }
  }

  ast::CompilationOptions options;
  options.flags = ast::CompilationFlags::IgnoreUnknownModules |
                  ast::CompilationFlags::AllowTopLevelIfacePorts |
                  ast::CompilationFlags::AllowUseBeforeDeclare;
  options.errorLimit = 32;
  ast::Compilation compilation(options);
  compilation.addSyntaxTree(tree);

  const ast::RootSymbol& root = compilation.getRoot();
  for (const auto& diagnostic : compilation.getAllDiagnostics()) {
    if (diagnostic.isError()) {
      result.error = std::string(toString(diagnostic.code));
      result.context = sourceLineText(*sourceManager, diagnostic.location);
      return result;
    }
  }

  const std::set<std::string> wanted(names.begin(), names.end());

  for (const auto* instance : root.topInstances) {
    if (!instance)
      continue;
    for (const auto& member : instance->body.members()) {
      if (!wanted.contains(std::string(member.name)))
        continue;
      const auto* value = member.as_if<ast::ValueSymbol>();
      if (!value)
        continue;
      const ast::Type& type = value->getType();
      const auto width = type.getBitWidth();
      if (width != 0)
        result.widths[std::string(member.name)] = static_cast<int64_t>(width);
    }

    EvidenceVisitor visitor(result.widths, wanted, unresolved, instance->body,
                            result.expressionEvidence);
    instance->body.visit(visitor);
  }

  result.ok = true;
  return result;
}

} // namespace

OracleResult TypeOracle::query(std::string_view moduleBody,
                               const std::vector<TentativeDecl>& tentative,
                               std::string_view preamble) const {
  std::string text;
  if (!preamble.empty()) {
    text += preamble;
    if (text.back() != '\n')
      text += '\n';
  }
  text += "module __mhdlc_oracle;\n";

  std::vector<TentativeDecl> sorted = tentative;
  std::sort(sorted.begin(), sorted.end(),
            [](const TentativeDecl& lhs, const TentativeDecl& rhs) {
              return lhs.name < rhs.name;
            });
  // Module-scope declarations come before the body so a module signal always
  // shadows a compilation-unit (preamble) function or typedef of the same
  // name. Slang resolves a variable declared after its use by checking the
  // parent scope first when use-before-declare is allowed, which would
  // otherwise pick the preamble declaration.
  for (const auto& decl : sorted)
    text += tentativeText(decl);
  text += moduleBody;
  if (!moduleBody.empty() && text.back() != '\n')
    text += '\n';
  text += "endmodule\n";

  std::vector<std::string> names;
  std::set<std::string> unresolved;
  names.reserve(sorted.size());
  for (const auto& decl : sorted) {
    names.push_back(decl.name);
    if (decl.width.isUnknown())
      unresolved.insert(decl.name);
  }
  return elaborate(text, names, unresolved);
}

OracleResult TypeOracle::elaborateWidths(std::string_view moduleText,
                                         const std::vector<std::string>& names) {
  return elaborate(moduleText, names, {});
}

OracleResult TypeOracle::probeWidths(const std::vector<ProbeParam>& params,
                                     const std::vector<ProbeDecl>& decls) {
  std::string text = "module __mhdlc_probe;\n";
  for (const auto& param : params)
    text += "  parameter " + param.name + " = " + param.valueExpr + ";\n";

  std::vector<std::string> names;
  for (const auto& decl : decls) {
    const std::string probeName = "__mhdlc_probe_" + decl.name;
    if (decl.rangeText.empty())
      text += "  logic " + probeName + ";\n";
    else
      text += "  logic [" + decl.rangeText + "] " + probeName + ";\n";
    names.push_back(probeName);
  }
  text += "endmodule\n";

  OracleResult result = elaborate(text, names, {});
  if (!result.ok)
    return result;

  // Map the probe member names back to the caller's names.
  std::map<std::string, int64_t> widths;
  for (size_t i = 0; i < decls.size(); ++i) {
    auto it = result.widths.find(names[i]);
    if (it != result.widths.end())
      widths[decls[i].name] = it->second;
  }
  result.widths = std::move(widths);
  return result;
}

ConstantValueResult ConstantValueOracle::evaluate(std::string_view moduleBody,
                                                  std::string_view exprText) {
  return evaluate(std::string_view{}, moduleBody, exprText);
}

ConstantValueResult ConstantValueOracle::evaluate(std::string_view preamble,
                                                  std::string_view moduleBody,
                                                  std::string_view exprText) {
  using namespace slang;

  ConstantValueResult result;
  std::string text;
  if (!preamble.empty()) {
    text += preamble;
    if (text.back() != '\n')
      text += '\n';
  }
  text += "module __mhdlc_const;\n";
  text += moduleBody;
  if (!text.empty() && text.back() != '\n')
    text += '\n';
  // An untyped probe keeps real-valued system calls (`$floor`, `$ceil`) as
  // real ConstantValues so the integrality check below can reject fractional
  // results instead of letting an `integer` conversion silently truncate.
  text += "localparam __mhdlc_value = (" + std::string(exprText) + ");\n";
  text += "endmodule\n";

  auto sourceManager = std::make_shared<SourceManager>();
  auto tree = syntax::SyntaxTree::fromFileInMemory(
      text, *sourceManager, "mhdlc_const_oracle.sv");
  if (!tree) {
    result.error = "failed to create syntax tree";
    return result;
  }
  for (const auto& diagnostic : tree->diagnostics()) {
    if (diagnostic.isError()) {
      result.error = std::string(toString(diagnostic.code));
      result.context = sourceLineText(*sourceManager, diagnostic.location);
      return result;
    }
  }

  ast::CompilationOptions options;
  options.flags = ast::CompilationFlags::IgnoreUnknownModules |
                  ast::CompilationFlags::AllowTopLevelIfacePorts |
                  ast::CompilationFlags::AllowUseBeforeDeclare;
  options.errorLimit = 32;
  ast::Compilation compilation(options);
  compilation.addSyntaxTree(tree);

  const ast::RootSymbol& root = compilation.getRoot();
  for (const auto& diagnostic : compilation.getAllDiagnostics()) {
    if (diagnostic.isError()) {
      result.error = std::string(toString(diagnostic.code));
      result.context = sourceLineText(*sourceManager, diagnostic.location);
      return result;
    }
  }

  for (const auto* instance : root.topInstances) {
    if (!instance)
      continue;
    for (const auto& member : instance->body.members()) {
      if (member.name != "__mhdlc_value")
        continue;
      const auto* parameter = member.as_if<ast::ParameterSymbol>();
      if (!parameter) {
        result.error = "constant probe is not a parameter";
        return result;
      }
      ConstantValue value = parameter->getValue();
      if (value.isReal() || value.isShortReal()) {
        const double real = value.isReal() ? value.real().v
                                           : value.shortReal().v;
        const double rounded = std::floor(real);
        if (real != rounded) {
          // Non-integral width is not a valid integer width.
          result.error = "constant probe is not an integral value";
          return result;
        }
        value = ConstantValue(SVInt(64, static_cast<uint64_t>(rounded), true));
      }
      if (!value.isInteger()) {
        result.error = "constant probe is not an integer";
        return result;
      }
      const std::optional<int64_t> integer = value.integer().as<int64_t>();
      if (!integer) {
        result.error = "constant probe does not fit in int64_t";
        return result;
      }
      result.ok = true;
      result.value = *integer;
      return result;
    }
  }
  result.error = "constant probe not found";
  return result;
}

} // namespace mhdlc::infer
