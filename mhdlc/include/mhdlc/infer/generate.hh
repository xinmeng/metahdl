#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "mhdlc/infer/diagnostics.hh"
#include "mhdlc/infer/ir.hh"
#include "mhdlc/infer/width.hh"

namespace mhdlc::infer {

/// Genvar chain of one generate loop nest.
///
/// Identifiers are atomic: `q_x_y` is one name, never `q`, `x`, `y`, and a
/// genvar is never expanded inside an identifier. Loops are emitted verbatim,
/// so every link is created without a constant value and name mapping is
/// identity; the chain only records which genvars enclose a scope and lets
/// `owns` apply the MetaHDL naming convention: a compiler-generated local must
/// embed each enclosing genvar as a `_<genvar>` segment. Module-level
/// declarations always keep their source identity.
class GenerateSubst {
public:
  GenerateSubst() = default;
  GenerateSubst(const GenerateSubst&) = default;
  GenerateSubst& operator=(const GenerateSubst&) = default;

  /// Appends one loop to @a parent. @a parent may be null for a top-level loop.
  GenerateSubst(const GenerateSubst* parent, std::string genvar,
                std::optional<int64_t> value);

  /// Maps @a name through every link of the chain. Links created for the
  /// preserved-generate pipeline carry no value, so this returns @a name
  /// unchanged today.
  std::string mapIdentifier(std::string_view name) const;
  /// Net-name form used for output identity; same behavior as
  /// @c mapIdentifier.
  std::string mapNetName(std::string_view name) const;

  /// True when @a name has at least one substitution point from this chain,
  /// whether or not the link has a constant value.
  bool owns(std::string_view name) const;

  /// True when @a genvar names one link of this chain.
  bool declares(std::string_view genvar) const;

  /// True when this chain is empty.
  bool empty() const { return !link_; }
  /// Genvar of the innermost link; empty for an empty chain.
  std::string genvar() const;
  /// Constant value of the innermost link; nullopt for an empty or symbolic
  /// chain.
  std::optional<int64_t> value() const;

private:
  struct Link {
    std::shared_ptr<const Link> parent;
    std::string genvar;
    std::optional<int64_t> value;
  };

  std::shared_ptr<const Link> link_;
};

/// How one generate construct is expanded by inference.
struct GeneratePlan {
  enum class Mode {
    ConstLoop,
    SymLoop,
    SelectedIf,
    SelectedCase,
    SymIf,
    SymCase,
  };

  Mode mode = Mode::ConstLoop;
  /// Genvar values of a constant loop, in iteration order.
  std::vector<int64_t> values;
  /// Selected branch for `if`/`case`; unused for loops.
  size_t branch = 0;
  /// True when the plan is symbolic (task C): a parameter-dependent loop
  /// bound or if/case condition. Such constructs are inferred once and
  /// re-emitted with their original control syntax, not unrolled.
  bool symbolic = false;
};

/// Plans how @a node is expanded.
///
/// Constant `for` loops are evaluated with @a scope's parameter environment:
/// module parameters fold through their default expressions and local
/// parameters/genvars of an enclosing iteration resolve through the scope
/// chain. The values are used for diagnostics and repeated-driver accounting;
/// the loop body itself is inferred once with a symbolic genvar. A symbolic
/// bound yields `Mode::SymLoop` with no values. A bound that cannot be folded
/// or is not an integer expression is reported as
/// `mhdl::infer.generate-bounds-unresolved`. A loop with more than the
/// documented iteration cap is reported as
/// `mhdl::infer.generate-too-many-iterations` and yields no values. Zero-trip
/// loops yield no values and no diagnostic.
GeneratePlan planGenerate(const GenerateNodeIR& node, const Scope& scope,
                          std::vector<Diagnostic>& diagnostics,
                          const ParamEnv* foldedParams = nullptr);

/// One member of an active generate construct that task A3 cannot lower.
struct GenerateGap {
  /// Offending member; null when @a node itself is the unsupported construct
  /// (a symbolic loop or an `if`/`case` branch).
  const slang::syntax::MemberSyntax* member = nullptr;
  /// Short member label used in the diagnostic (`rawcode`, `instance`, ...).
  std::string label;
};

/// True when @a syntax is an instantiation written in standard SystemVerilog
/// form: an explicit instance name, an explicit connection list, and only
/// named `.port(...)`, implicit named `.port`, ordered or `.*` connections.
/// MetaHDL extensions (omitted instance name or connection list, dotless or
/// bare connection items, connection rules) make it false.
bool isPlainSVInstance(const slang::syntax::MetaHDLInstanceSyntax& syntax);

/// Returns the first reason @a node cannot be synthesized by lowering.
///
/// A construct is lowerable when lowering can replace it at its original
/// member slot without emitting invalid SystemVerilog:
///
/// - a planned `for` generate loop (constant or symbolic), which is
///   re-emitted with its original header and has every MetaHDL member
///   synthesized from one symbolic iteration scope;
/// - a `generate ... endgenerate` region whose members are all lowerable or
///   pure SystemVerilog pass-through;
/// - a pure SystemVerilog `if`/`case` construct printed with substitution.
///
/// Functions and tasks are standard SystemVerilog and stay verbatim in every
/// generate context; a plain SystemVerilog instantiation (see
/// @c isPlainSVInstance) is pass-through except where inference synthesizes
/// it. Constructs that keep a generate construct fail-closed are rawcode,
/// `metahdl` control/message/exit/parse statements, port declarations,
/// interface instance declarations (the paren-less `bus_if bus;` form; the
/// parenthesized `bus_if bus();` form is a plain SystemVerilog instance),
/// MetaHDL-only instance forms (`moda u;`, an omitted instance name or
/// connection list, connection rules) and `ff`/`fsm`/`fsm_nc` or `nonport`
/// directly inside a bare `generate ... endgenerate` region.
std::optional<GenerateGap> findGenerateGap(const GenerateNodeIR& node);

/// True when lowering synthesizes @a node instead of printing it as-is.
bool generateNodeLowerable(const GenerateNodeIR& node);

/// Collects the fail-closed diagnostics of every generate construct that
/// lowering will not synthesize.
///
/// This replaces the blanket `collectGenerateDiagnostics` walk for
/// `inferModule`: a lowerable construct contributes no diagnostic (A3 lowers
/// it); every other active construct reports the members lowering cannot
/// synthesize in context as `mhdl::infer.generate-unsupported`, in source
/// order, under the label @c memberLowerable computes. A construct inference
/// could not plan (an unplanned loop or an active `if`/`case`) is diagnosed by
/// `mhdl::infer.generate-bounds-unresolved` instead.
std::vector<Diagnostic> collectGenerateGaps(const ModuleIR& ir);

} // namespace mhdlc::infer
