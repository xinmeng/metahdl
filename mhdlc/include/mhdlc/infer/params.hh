#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mhdlc/infer/diagnostics.hh"
#include "mhdlc/infer/ir.hh"
#include "mhdlc/infer/width.hh"
#include "mhdlc/module_db.hh"

namespace mhdlc::infer {

/// Parameter environment for one module or instance.
///
/// Parameters map to symbolic value expressions (not their bit widths), e.g.
/// `parameter C = A + B` binds `C` to `A + B`. Unbound names stay symbolic, so
/// wrapper-level parameters keep their parameterization (`SETA`, `SETB`).
class ParamEnv {
public:
  void bind(std::string name, WidthExpr value);

  /// Returns the binding of @a name, or nullptr when unbound.
  const WidthExpr* find(std::string_view name) const;

  bool empty() const { return values_.empty(); }
  const std::map<std::string, WidthExpr>& values() const { return values_; }

  /// Symbolic source spelling of a concrete binding, used when folding a
  /// genvar-dependent width for one iteration (`gv1 = 1` may spell `N - 1`).
  void bindSpelling(std::string name, WidthExpr value);
  const WidthExpr* findSpelling(std::string_view name) const;
  const std::map<std::string, WidthExpr>& spellings() const { return spellings_; }

  /// Override dependency metadata. Module parameters are overridable;
  /// localparams whose initializer depends on them are override-dependent.
  /// Width comparisons use this to avoid freezing a default-derived constant
  /// when a parameter override could change which candidate is widest.
  void markOverridable(std::string name);
  void markOverrideDependent(std::string name);
  bool isOverridable(std::string_view name) const;
  bool isOverrideDependent(std::string_view name) const;
  bool hasOverrideMetadata() const {
    return !overridable_.empty() || !overrideDependent_.empty();
  }
  bool dependsOnOverride(const WidthExpr& value) const;
  void copyOverrideMetadataFrom(const ParamEnv& other);

  /// Genvar metadata: names bound as a generate-loop genvar. Width spelling
  /// checks this so a width range never names a genvar, even when the open
  /// loop header cannot be spelled symbolically.
  void markGenvar(std::string name);
  bool isGenvar(std::string_view name) const;
  bool hasGenvarMetadata() const { return !genvars_.empty(); }
  bool dependsOnGenvar(const WidthExpr& value) const;
  /// Drops genvar marks for a local join whose width is emitted inside the
  /// generate loop, where a genvar reference remains in scope.
  void clearGenvars() { genvars_.clear(); }

  /// Recursively expands bound parameter symbols. Bounded depth, so cyclic
  /// defaults terminate instead of recursing forever.
  WidthExpr substitute(const WidthExpr& value) const;

private:
  std::map<std::string, WidthExpr> values_;
  std::map<std::string, WidthExpr> spellings_;
  std::set<std::string> overridable_;
  std::set<std::string> overrideDependent_;
  std::set<std::string> genvars_;
};

/// Value parameters/localparams of every package declared in the same MetaHDL
/// compilation unit, keyed by package name. Values are folded in declaration
/// order; a non-constant initializer leaves the name unbound.
using PackageConstants = std::map<std::string, ParamEnv>;
PackageConstants collectPackageConstants(
    const slang::syntax::MetaHDLModuleSyntax& unit);

/// Declaration text of the packages parsed earlier in the same compilation,
/// in parse order: {package name, compact declaration}. The driver captures
/// the text right after parsing a file, so later files can show the package
/// to the constant and type oracle even when its file does not compile.
using PackageDeclarations = std::vector<std::pair<std::string, std::string>>;
PackageDeclarations collectPackageDeclarations(
    const slang::syntax::MetaHDLModuleSyntax& unit);

/// Compact declaration text of the top-level functions/tasks and typedefs
/// that come from included buffers of a MetaHDL unit (the root `.mhdl` file's
/// own declarations stay module-local). Duplicate texts are emitted once so
/// repeated includes do not duplicate the oracle declarations.
std::vector<std::string> collectGlobalDeclarations(
    const slang::syntax::MetaHDLModuleSyntax& unit, slang::BufferID rootBuffer);

/// Symbolic environment of the module being inferred: every parameter maps to
/// its own name, preserving parameterization (`[W-1:0]` stays `W`).
///
/// @a externalPackages holds packages compiled before this file in the current
/// compilation (file-list order). A package declared in this unit shadows an
/// earlier external definition of the same name.
ParamEnv moduleParamEnv(const ModuleIR& ir,
                        const PackageConstants* externalPackages = nullptr);

/// Evaluates a constant function call in @a values; returns nullopt when the
/// call cannot be folded.
using ConstantCallEvaluator =
    std::function<std::optional<int64_t>(const slang::syntax::ExpressionSyntax&,
                                         const ParamEnv&)>;

/// Constant-value view of @a symbolic: parameters and localparams whose
/// default expressions fold in declaration order are bound to their numeric
/// values. Used only for width comparisons; generated text keeps the symbolic
/// spelling from moduleParamEnv so parameterization survives.
ParamEnv moduleConstantEnv(const ModuleIR& ir, const ParamEnv& symbolic,
                           const ConstantCallEvaluator& constantCallEvaluator = {});

/// Builds the parameter environment of one instantiation.
///
/// Overrides (named `.A(2)`, MetaHDL `A = 2`, and positional) are evaluated in
/// @a parent; unspecified parameters use their default expressions from the
/// instantiated module, evaluated in this environment. Width conflicts and bad
/// overrides are reported into @a diagnostics.
ParamEnv buildInstanceEnv(
    const mhdlc::ModuleInterface& interface, const InstanceIR& instance,
    const ParamEnv& parent, std::vector<Diagnostic>& diagnostics,
    const ConstantCallEvaluator& constantCallEvaluator = {});

/// Derives the constant array range of an interface port from its unpacked
/// dimension text.
///
/// @a rangeText is the whitespace-stripped run of simple ranges recorded by the
/// IB parser (for example `N-1:0` or `0:0][N-1:0`). Every dimension is folded
/// independently and the results are joined in source order with the same `][`
/// convention PortInfo.arrayDimExpr uses (`0:0][3:0`). Parameter identifiers
/// are substituted as whole tokens through @a params and the two endpoints of
/// each dimension are constant-folded independently, so the source endpoint
/// order survives (`0:N-1` yields `0:3`, not `3:0`). Returns nullopt when
/// @a rangeText is not a run of simple ranges or when any endpoint does not
/// fold to a constant (an unbound name, a function call, division by zero,
/// ...). No output is ever derived from a partial substitution.
std::optional<std::string> interfaceArrayRange(std::string_view rangeText,
                                               const ParamEnv& params);

/// Bit width of an instance port in @a params.
///
/// Empty range text means a 1-bit scalar. When every bound parameter is
/// concrete, slang folds the range; otherwise the range is evaluated
/// symbolically so parameter names are preserved.
WidthExpr instancePortWidth(const mhdlc::PortInfo& port, const ParamEnv& params,
                            const ConstantCallEvaluator& constantCallEvaluator = {});

/// Per-dimension packed shape of an instance port with multiple packed
/// dimensions (MDA): one bit width per dimension plus the canonical range
/// text joined by `][` (`[A-1:0][4:0]` -> {A, 5}, `3:0][4:0`).
struct InstancePortShape {
  std::vector<WidthExpr> dims;
  std::string text;
};

/// Packed shape of a multi-dimensional packed instance port, folded through
/// @a params.
///
/// Returns nullopt for scalar ports (their flat range already spells the
/// single dimension), ports whose width is unknown, and dimensions that do
/// not fold to a spellable range. The product of @a dims equals the port's
/// flat bit width.
std::optional<InstancePortShape> instancePortShape(
    const mhdlc::PortInfo& port, const ParamEnv& params,
    const ConstantCallEvaluator& constantCallEvaluator = {});

} // namespace mhdlc::infer
