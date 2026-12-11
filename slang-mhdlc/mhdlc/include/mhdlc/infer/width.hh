#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "mhdlc/infer/diagnostics.hh"
#include "mhdlc/infer/ir.hh"
#include "slang/syntax/AllSyntax.h"

namespace mhdlc::infer {

/// Symbolic integer expression used for widths, parameter values and packed
/// dimensions.
///
/// The tree is normalized eagerly (constant folding and simple reassociation)
/// so that `[W-1:0]` yields the symbolic width `W` and `[C-1:0]` with
/// `C = SETA + 5` yields `SETA + 5`.
struct WidthExpr {
  enum class Kind {
    Unknown,
    Constant,
    Symbol,
    Add,
    Sub,
    Mul,
    Div,
    Mod,
    Power,
    Max,
    Function,
  };

  Kind kind = Kind::Unknown;
  int64_t value = 0;
  std::string name;
  std::vector<WidthExpr> args;

  static WidthExpr unknown();
  static WidthExpr constant(int64_t value);
  static WidthExpr symbol(std::string name);
  static WidthExpr function(std::string name, std::vector<WidthExpr> args);
  static WidthExpr binary(Kind kind, WidthExpr left, WidthExpr right);
  /// Canonical join: nested Max nodes are flattened, duplicates removed and
  /// arguments sorted, so @c max is idempotent and its result has structural
  /// equality with an equivalent re-join.
  static WidthExpr max(WidthExpr left, WidthExpr right);

  static WidthExpr add(WidthExpr left, WidthExpr right) {
    return binary(Kind::Add, std::move(left), std::move(right));
  }
  static WidthExpr sub(WidthExpr left, WidthExpr right) {
    return binary(Kind::Sub, std::move(left), std::move(right));
  }
  static WidthExpr mul(WidthExpr left, WidthExpr right) {
    return binary(Kind::Mul, std::move(left), std::move(right));
  }

  bool isUnknown() const { return kind == Kind::Unknown; }
  bool isConstant() const { return kind == Kind::Constant; }

  /// Folds the tree when every leaf is constant. Returns nullopt for symbolic
  /// or unknown expressions.
  std::optional<int64_t> constantValue() const;

  /// True when the expression contains a Max join. Such a width has no
  /// SystemVerilog range representation, so it must never reach port text.
  bool containsMax() const;

  /// Deterministic canonical text (spaces around binary operators, minimal
  /// parentheses).
  std::string toString() const;

  bool operator==(const WidthExpr& other) const = default;
};

/// Evaluates @a expr as a symbolic integer value.
///
/// Parameters bound through Scope::WidthLookup are substituted; unbound
/// parameter names stay symbolic. Signals are not constants and yield Unknown.
WidthExpr evalConstant(const slang::syntax::ExpressionSyntax& expr, const Scope& scope);
WidthExpr evalConstant(const slang::syntax::ExpressionSyntax& expr, const Scope& scope,
                       std::vector<Diagnostic>& diagnostics);

/// Phase A bit-width inference for an expression (spec 5.3 / plan Task 23).
WidthExpr inferWidth(const slang::syntax::ExpressionSyntax& expr, const Scope& scope);
WidthExpr inferWidth(const slang::syntax::ExpressionSyntax& expr, const Scope& scope,
                     std::vector<Diagnostic>& diagnostics);

/// Bit width of a packed dimension (e.g. `[W-1:0]` -> W, `[7 -: 4]` -> 4).
WidthExpr dimensionWidth(const slang::syntax::VariableDimensionSyntax& dimension,
                         const Scope& scope,
                         std::vector<Diagnostic>* diagnostics = nullptr);

/// Bit width of a data type (packed dimensions, predefined integer sizes).
/// Struct/named/MDA types report an M2 warning and yield Unknown.
WidthExpr typeWidth(const slang::syntax::DataTypeSyntax& type, const Scope& scope,
                    std::vector<Diagnostic>* diagnostics = nullptr);

/// Canonical range text (without brackets) for a width in bits: 8 -> "7:0",
/// 1 -> "" (scalar), a symbolic W -> "W - 1:0". Unknown -> empty.
std::string widthRangeText(const WidthExpr& widthBits);

} // namespace mhdlc::infer
