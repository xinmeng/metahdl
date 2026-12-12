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

/// Genvar substitution chain of one generate iteration.
///
/// Inference keeps every local name exactly as written; a `GenerateSubst` only
/// records how that name maps to the output identity of a concrete iteration:
///
/// - a standalone genvar token maps to its decimal value (`i` -> `0`);
/// - a `_<genvar>` segment whose genvar ends at a `_` or at the end of the
///   identifier maps to `_<value>` (`q_i_j` -> `q_0_j`);
/// - nested loops compose because every link of the chain is applied in turn
///   (`q_i_j` -> `q_0_1`).
///
/// A link without a constant value (a symbolic loop) keeps its names unchanged.
class GenerateSubst {
public:
  GenerateSubst() = default;
  GenerateSubst(const GenerateSubst&) = default;
  GenerateSubst& operator=(const GenerateSubst&) = default;

  /// Appends one loop to @a parent. @a parent may be null for a top-level loop.
  GenerateSubst(const GenerateSubst* parent, std::string genvar,
                std::optional<int64_t> value);

  /// Maps @a name through every link of the chain.
  std::string mapIdentifier(std::string_view name) const;
  /// Net-name form used for output identity. Currently identical to
  /// @c mapIdentifier; A3 applies the same token rules to both.
  std::string mapNetName(std::string_view name) const;

  /// True when @a name has at least one substitution point from this chain,
  /// whether or not the link has a constant value.
  bool owns(std::string_view name) const;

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
/// chain. A symbolic bound yields `Mode::SymLoop` with no values (full symbolic
/// inference is a later task); a bound that cannot be folded or is not an
/// integer expression is reported as `mhdl::infer.generate-bounds-unresolved`.
/// A loop with more than the documented iteration cap is reported as
/// `mhdl::infer.generate-too-many-iterations` and yields no values. Zero-trip
/// loops yield no values and no diagnostic.
GeneratePlan planGenerate(const GenerateNodeIR& node, const Scope& scope,
                          std::vector<Diagnostic>& diagnostics);

/// One member of an active generate construct that task A3 cannot lower.
struct GenerateGap {
  /// Offending member; null when @a node itself is the unsupported construct
  /// (a symbolic loop or an `if`/`case` branch).
  const slang::syntax::MemberSyntax* member = nullptr;
  /// Short member label used in the diagnostic (`rawcode`, `instance`, ...).
  std::string label;
};

/// Returns the first reason @a node cannot be synthesized by lowering.
///
/// A construct is lowerable when lowering can replace it at its original
/// member slot without emitting invalid SystemVerilog:
///
/// - a constant `for` generate loop with a complete iteration plan
///   (`GenerateNodeIR::planned`, including a zero-trip loop) whose members are
///   all declarations, pass-through SystemVerilog members, inferred ff/fsm
///   blocks, inferred MetaHDL instances, local parameters, or nested lowerable
///   loops;
/// - a `generate ... endgenerate` region whose members are all lowerable or
///   pure SystemVerilog pass-through;
/// - a pure SystemVerilog `if`/`case` construct printed with substitution.
///
/// Rawcode, `metahdl` control/message/exit/parse statements, port declarations,
/// subroutines, interface instances, symbolic loops and `if`/`case` constructs
/// that contain MetaHDL keep the surrounding construct fail-closed.
std::optional<GenerateGap> findGenerateGap(const GenerateNodeIR& node);

/// True when lowering synthesizes @a node instead of printing it as-is.
bool generateNodeLowerable(const GenerateNodeIR& node);

/// Collects the fail-closed diagnostics of every generate construct that
/// lowering will not synthesize.
///
/// This replaces the blanket `collectGenerateDiagnostics` walk for
/// `inferModule`: a lowerable construct contributes no diagnostic (A3 lowers
/// it), every other active construct keeps reporting its MetaHDL members as
/// `mhdl::infer.generate-unsupported`, in source order.
std::vector<Diagnostic> collectGenerateGaps(const ModuleIR& ir);

} // namespace mhdlc::infer
