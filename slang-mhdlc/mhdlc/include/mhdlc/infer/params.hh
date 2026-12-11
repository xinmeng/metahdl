#pragma once

#include <map>
#include <string>
#include <string_view>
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

  /// Recursively expands bound parameter symbols. Bounded depth, so cyclic
  /// defaults terminate instead of recursing forever.
  WidthExpr substitute(const WidthExpr& value) const;

private:
  std::map<std::string, WidthExpr> values_;
};

/// Symbolic environment of the module being inferred: every parameter maps to
/// its own name, preserving parameterization (`[W-1:0]` stays `W`).
ParamEnv moduleParamEnv(const ModuleIR& ir);

/// Builds the parameter environment of one instantiation.
///
/// Overrides (named `.A(2)`, MetaHDL `A = 2`, and positional) are evaluated in
/// @a parent; unspecified parameters use their default expressions from the
/// instantiated module, evaluated in this environment. Width conflicts and bad
/// overrides are reported into @a diagnostics.
ParamEnv buildInstanceEnv(const mhdlc::ModuleInterface& interface,
                          const InstanceIR& instance, const ParamEnv& parent,
                          std::vector<Diagnostic>& diagnostics);

/// Bit width of an instance port in @a params.
///
/// Empty range text means a 1-bit scalar. When every bound parameter is
/// concrete, slang folds the range; otherwise the range is evaluated
/// symbolically so parameter names are preserved.
WidthExpr instancePortWidth(const mhdlc::PortInfo& port, const ParamEnv& params);

} // namespace mhdlc::infer
