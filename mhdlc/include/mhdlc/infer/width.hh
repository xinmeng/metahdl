#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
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

  /// True when the expression contains a Max join. A Max only remains when an
  /// operand has no numeric value; such a width has no range spelling.
  bool containsMax() const;

  /// True when the expression contains an Unknown node anywhere in the tree.
  /// Such a width has no SystemVerilog range representation and must never
  /// reach port text.
  bool containsUnknown() const;

  /// Deterministic canonical text (spaces around binary operators, minimal
  /// parentheses).
  std::string toString() const;

  bool operator==(const WidthExpr& other) const = default;
};

struct ResolvedInstance;
class ParamEnv;

/// One concrete iteration environment per generate-loop iteration, used to
/// fold widths containing genvar references.
using GenvarEnvs = std::vector<ParamEnv>;

/// Joins two width candidates of an undeclared signal. Unknown is the bottom
/// element. Candidates that fold to a numeric value under @a params are ranked
/// by that value: the wider one wins and equal sizes keep the spelling that
/// references a parameter, so the width stays parameterized. Two candidates
/// without numeric values join to a canonical `max`, which has no range
/// spelling. When @a selectedByValue is non-null it is set to true once a
/// choice by value involves an override-dependent candidate, so the result
/// depends on the parameter values in effect.
WidthExpr joinWidth(const WidthExpr& current, const WidthExpr& candidate,
                    const ParamEnv* params = nullptr,
                    const GenvarEnvs* genvarEnvs = nullptr,
                    bool* selectedByValue = nullptr);

/// Picks between two distinct candidates that fold to the same numeric value:
/// the one referencing a bound parameter keeps the width parameterized; when
/// both or neither do, the canonically first spelling wins so the result does
/// not depend on the order of the joins.
WidthExpr selectEqualWidth(const WidthExpr& left, const WidthExpr& right,
                           const ParamEnv& params);

/// True when @a value references a name bound by @a params.
bool referencesParam(const WidthExpr& value, const ParamEnv& params);

/// Folds every Max node whose operands have numeric values under @a params
/// to the operand carrying the largest value. Ties keep the first operand that
/// references a bound parameter, preserving parameterization. Max nodes that
/// cannot be evaluated stay in place. When @a genvarEnvs is non-empty, each
/// environment supplies one concrete generate-loop iteration, so a Max
/// containing genvars folds to the widest iteration value. When
/// @a selectedByValue is non-null it is set to true once a Max is folded and
/// an override-dependent operand takes part.
WidthExpr reduceMaxWithParams(const WidthExpr& value, const ParamEnv& params,
                              const GenvarEnvs* genvarEnvs = nullptr,
                              bool* selectedByValue = nullptr);

/// One width constraint contributed by an assignment or an instance port.
///
/// Constraints are snapshotted while the lexical scope is alive: block scopes
/// created by the walker are temporaries, so only the resolved target names,
/// the expression pointers and a reference to the owning scope are kept. The
/// scope matters for generate iterations, whose local declarations shadow
/// module names and whose genvar is a bound parameter.
struct WidthConstraint {
  std::vector<std::string> targets;
  const slang::syntax::ExpressionSyntax* rhs = nullptr;
  /// LHS expression; kept so an MDA select chain can contribute its effective
  /// selected width instead of the whole declared array width.
  const slang::syntax::ExpressionSyntax* lhs = nullptr;
  /// Width of the selected LHS slice when @c lhs is a multi-dimensional packed
  /// select chain. Unset for plain identifiers and single-dimension selects,
  /// which keep the historical whole-declaration comparison.
  std::optional<WidthExpr> lhsWidth;
  /// Remaining packed shape of the selected LHS slice when @c lhs is an
  /// explicit multi-dimensional packed select chain (e.g. `var[1][2]` of
  /// `[1:0][2:0][3:0][4:0]` leaves `{4, 5}`). Used as the required shape of an
  /// undeclared RHS select base.
  std::optional<std::vector<WidthExpr>> lhsSelectedShape;
  /// Set for constraints whose width is already known (instance ports).
  std::optional<WidthExpr> fixed;
  /// Packed shape of an instance port with multiple packed dimensions (MDA):
  /// one width per dimension plus the canonical range text (`3:0][4:0`). An
  /// undeclared connected net keeps this structure for its declaration
  /// instead of flattening to a vector of the same total width.
  std::optional<std::vector<WidthExpr>> shape;
  std::string shapeText;
  /// Selected width of an explicit connection slice, e.g. `.o1(net[10:0])`.
  /// Unlike @c fixed it never constrains a declared or select-shape base net to
  /// the selected width: it is width evidence for an otherwise unconstrained
  /// (undeclared) net only.
  std::optional<WidthExpr> sliceWidth;
  /// True when the lvalue is a concatenation. Its operands each contribute
  /// their own width to the assignment, so the whole right-hand side must not
  /// size any single operand (a legacy implicit net stays one bit).
  bool concatTarget = false;
  /// Description used in conflict diagnostics; empty means an assignment.
  std::string source;
  /// Lexical scope the right-hand side and the target names belong to. Null
  /// means the module scope.
  const Scope* scope = nullptr;
  /// Procedure-local declarations visible when the assignment was recorded.
  /// The map outlives the walker and is used to build a persistent evaluation
  /// scope for the width fixed point.
  struct LocalTypeRef {
    const slang::syntax::DataTypeSyntax* type = nullptr;
    size_t unpackedDims = 0;
  };
  std::map<std::string, LocalTypeRef> localTypes;
  slang::SourceLocation location;
};

/// Initial Phase A width of one declaration.
///
/// `nonport` declarations are internal signals with an inferred width: they
/// start unresolved (the legacy 1-bit default) and widen with their drivers.
/// A ranged `nonport [2:0] name;` declares its packed width explicitly.
WidthExpr declarationWidth(const DeclIR& decl, const Scope& scope,
                           std::vector<Diagnostic>& diagnostics);

/// Builds the width constraints contributed by instance connections:
/// a plain net takes the instantiated port's width (with parameter overrides
/// substituted); an explicit slice contributes the selected width as evidence
/// for an undeclared base net only, never as a fixed base-net width (manual
/// modd example). Right-hand sides of explicit slices are evaluated in
/// @a scope.
std::vector<WidthConstraint> instanceWidthConstraints(
    const std::vector<ResolvedInstance>& instances,
    const std::vector<ParamEnv>& instanceEnvs, const Scope& scope,
    std::vector<Diagnostic>& diagnostics,
    const std::function<std::optional<int64_t>(
        const slang::syntax::ExpressionSyntax&, const ParamEnv&)>&
        constantCallEvaluator = {});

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
/// Like above, but a plain assignment pattern (`'{...}` without a type prefix)
/// uses @a targetWidth as its contextual type width when that width is known.
WidthExpr inferWidth(const slang::syntax::ExpressionSyntax& expr, const Scope& scope,
                     std::vector<Diagnostic>& diagnostics,
                     const WidthExpr* targetWidth);

/// Width of an assignment right-hand side.
///
/// Context-determined operators (`+`, bitwise `&|^`, `?:`) let the other
/// operand supply the width, so an unsized literal does not inject its default
/// 32-bit candidate when another operand is present. An expression made only
/// of unsized literals keeps the legacy 32-bit width.
WidthExpr inferAssignmentWidth(const slang::syntax::ExpressionSyntax& expr,
                               const Scope& scope);
WidthExpr inferAssignmentWidth(const slang::syntax::ExpressionSyntax& expr,
                               const Scope& scope,
                               std::vector<Diagnostic>& diagnostics,
                               const WidthExpr* targetWidth = nullptr);

/// Bit width of a packed dimension (e.g. `[W-1:0]` -> W, `[7 -: 4]` -> 4).
WidthExpr dimensionWidth(const slang::syntax::VariableDimensionSyntax& dimension,
                         const Scope& scope,
                         std::vector<Diagnostic>* diagnostics = nullptr);

/// Packed shape of a plain vector declaration, outermost dimension first.
///
/// The innermost element width is the last entry, so `logic [1:0][2:0]` yields
/// `{2, 3, 1}` and `int [3:0]` yields `{4, 32}`. Multi-dimensional packed
/// declarations therefore multiply to their true width, and a select chain can
/// consume dimensions from the front. An inline struct/union/enum keeps its
/// packed layout as the innermost entry, and a named type with packed selectors
/// (`byte_t [3:0]`) uses every selector plus the typedef width when the module
/// database knows the typedef. Returns nullopt for a bare named type, a
/// keyword type, or a dimension form this engine cannot reduce to a width.
std::optional<std::vector<WidthExpr>> packedTypeShape(
    const slang::syntax::DataTypeSyntax& type, const Scope& scope,
    std::vector<Diagnostic>* diagnostics = nullptr);

/// Bit width of a data type (packed dimensions, predefined integer sizes).
/// Plain packed vector types resolve every dimension (multi-dimensional packed
/// arrays are the product of their dimensions plus the keyword element width);
/// a named type with packed selectors (`byte_t [3:0]`) resolves when the module
/// database knows the typedef; a bare named type stays Unknown because the
/// declaration IR owns its definition lookup. Inline struct/union/enum types
/// multiply their packed layout width by every packed dimension.
WidthExpr typeWidth(const slang::syntax::DataTypeSyntax& type, const Scope& scope,
                    std::vector<Diagnostic>* diagnostics = nullptr);

/// Number of packed selectors attached to the final identifier of a named type
/// (`byte_t [3:0]` -> 1). Zero for every other data type.
size_t namedTypeSelectorCount(const slang::syntax::DataTypeSyntax& type);

/// Packed selectors attached to a named type reference
/// (`byte_t [3:0]`), or nullptr when the type carries none.
const slang::syntax::SyntaxList<slang::syntax::ElementSelectSyntax>*
namedTypePackedSelectors(const slang::syntax::DataTypeSyntax& type);

/// Resolves every module-body typedef of @a moduleScope into its local type
/// table and reports `mhdl::infer.unknown-type` for a definition that cannot be
/// represented: an unknown or ambiguous base type, a recursive/self-referential
/// definition, an unpacked struct/union or typedef, and a non-integer keyword
/// type. A failed definition is recorded with @c widthUnknown so no consumer can
/// fall back to a same-named IB typedef or guess a vector width.
///
/// The width engine needs the scope's WidthLookup installed so parameter-bound
/// dimensions fold. Calling it again is a no-op for already resolved names.
void resolveLocalTypedefs(Scope& moduleScope, std::vector<Diagnostic>& diagnostics);

/// Resolved metadata of module-body typedef @a name visible from @a scope, or
/// nullptr when @a name is not a local typedef.
const IbTypeInfo* findLocalTypeInfo(const Scope& scope, std::string_view name);

/// Complete descriptor of one declaration type resolved in a lexical scope.
///
/// Mirrors the metadata of an IB typedef so assignment validation can inspect
/// both named typedefs (local or package) and inline struct/union records:
/// width, member layout, unpacked flag and canonical identity. Source spelling
/// stays in @c typeName / @c typePackage for diagnostics and emission.
struct TypeDescriptor {
  bool isTyped = false;
  /// False when a named type could not be resolved (unknown/missing).
  bool resolved = false;
  std::string typeName;
  std::string typePackage;
  IbTypeKind kind = IbTypeKind::Unknown;
  int64_t width = 0;
  bool widthUnknown = true;
  std::vector<IbTypeMemberInfo> members;
  bool unpacked = false;
  std::string canonicalName;
  std::string canonicalPackage;
  /// True when packed dimensions/selectors are applied to an unpacked type.
  bool packedSelectorsOnUnpacked = false;
};

/// Resolves @a type as declared in @a scope. Named types consult the local
/// typedef table and the scope's width lookup (ModuleDB); inline struct/union
/// types are described with the packed width rules, member unpacked flags and
/// a unique inline identity. Unknown types yield @c resolved false; no
/// diagnostics are emitted.
TypeDescriptor describeDeclaredType(const slang::syntax::DataTypeSyntax& type,
                                    const Scope& scope);

/// Deterministic identity of an anonymous (inline) type syntax node. Two uses
/// of the same declaration share it; separate anonymous declarations differ.
std::string inlineTypeIdentity(const slang::syntax::SyntaxNode& node);

/// True when M1 cannot infer a width for @a type: struct/union/enum and
/// non-integer keyword types without a packed layout, plus any type with a
/// packed dimension form this engine cannot reduce to a width (all resolvable
/// multi-dimensional packed ranges are supported).
bool isUnsupportedDeclType(const slang::syntax::DataTypeSyntax& type);

/// Canonical range text (without brackets) for a width in bits: 8 -> "7:0",
/// 1 -> "" (scalar), a symbolic W -> "W - 1:0". A Max only remains when one
/// of its operands has no numeric value; such a width, an Unknown and a tree
/// containing an Unknown node have no range spelling and yield an empty
/// string.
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
