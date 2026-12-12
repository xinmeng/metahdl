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

} // namespace mhdlc::infer
