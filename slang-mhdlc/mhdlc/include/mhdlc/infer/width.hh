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

/// Packed shape of a plain vector declaration, outermost dimension first.
///
/// The innermost element width is the last entry, so `logic [1:0][2:0]` yields
/// `{2, 3, 1}` and `int [3:0]` yields `{4, 32}`. Multi-dimensional packed
/// declarations therefore multiply to their true width, and a select chain can
/// consume dimensions from the front. Returns nullopt for types without a
/// syntactic packed vector shape (named/struct/union/enum/keyword) or for a
/// dimension form this engine cannot reduce to a width.
std::optional<std::vector<WidthExpr>> packedTypeShape(
    const slang::syntax::DataTypeSyntax& type, const Scope& scope,
    std::vector<Diagnostic>* diagnostics = nullptr);

/// Bit width of a data type (packed dimensions, predefined integer sizes).
/// Plain packed vector types resolve every dimension (multi-dimensional packed
/// arrays are the product of their dimensions plus the keyword element width);
/// named/struct/union/enum types stay Unknown.
WidthExpr typeWidth(const slang::syntax::DataTypeSyntax& type, const Scope& scope,
                    std::vector<Diagnostic>* diagnostics = nullptr);

/// True when M1 cannot infer a width for @a type: named/struct/union/enum and
/// non-integer keyword types, plus integer/implicit types with a packed
/// dimension form this engine cannot reduce to a width (all resolvable
/// multi-dimensional packed ranges are supported).
bool isUnsupportedDeclType(const slang::syntax::DataTypeSyntax& type);

/// Canonical range text (without brackets) for a width in bits: 8 -> "7:0",
/// 1 -> "" (scalar), a symbolic W -> "W - 1:0". Unknown -> empty.
std::string widthRangeText(const WidthExpr& widthBits);

/// Bit width of a declaration's packed dimension list, e.g. `[2:0]` -> 3 and
/// `[1:0][7:0]` -> 16. Returns Unknown when any dimension is unresolved.
WidthExpr packedDimensionsWidth(
    const slang::syntax::SyntaxList<slang::syntax::VariableDimensionSyntax>& dimensions,
    const Scope& scope, std::vector<Diagnostic>* diagnostics = nullptr);

/// Declared packed range text (without brackets) of a dimension list, in source
/// order and joined the same way as @c declaredRangeText(DataTypeSyntax).
std::string declaredRangeText(
    const slang::syntax::SyntaxList<slang::syntax::VariableDimensionSyntax>& dimensions,
    const Scope& scope);

/// Declared packed range text (without brackets) of @a type, e.g. `[15:8]` ->
/// "15:8", `[0:7]` -> "0:7", `[W-1:0]` -> "W - 1:0".
///
/// M1 preserves the indexing a declaration spells out instead of rewriting
/// every range to `(width-1):0`. Bounds are evaluated symbolically; when either
/// bound is unknown the original tokens are printed compactly so the generated
/// range still refers to the same names. A multi-dimensional packed type keeps
/// every dimension in source order, joined the same way PortInfo.widthExpr
/// stores IB packed arrays: `[1:0][2:0]` -> "1:0][2:0".
std::string declaredRangeText(const slang::syntax::DataTypeSyntax& type,
                              const Scope& scope);

} // namespace mhdlc::infer
