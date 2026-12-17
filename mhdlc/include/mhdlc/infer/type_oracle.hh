#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "mhdlc/infer/diagnostics.hh"
#include "mhdlc/infer/width.hh"

namespace mhdlc::infer {

/// A tentative declaration injected into the oracle module text.
struct TentativeDecl {
  std::string name;
  /// Width in bits. Unknown is declared as a scalar (the legacy 1-bit default
  /// for undeclared nets); it is widened by elaborated expression evidence.
  WidthExpr width;
  /// Bracket-inclusive packed dimensions for an inferred MDA select base,
  /// e.g. "[2:0][4:0]". When set it replaces the flat width range so the
  /// oracle can elaborate chained selects on the base.
  std::string packedDimsText;
};

/// Result of one slang elaboration.
struct OracleResult {
  bool ok = false;
  /// Inferred widths in bits, keyed by identifier. These combine declared
  /// member widths with the widths read back from elaborated assignment
  /// expressions.
  std::map<std::string, int64_t> widths;
  /// Number of assignment expressions that contributed width evidence.
  size_t expressionEvidence = 0;
  /// First parse/elaboration error code, when @c ok is false.
  std::string error;
  /// Source line that triggered the first error, when available.
  std::string context;
};

/// Phase B type oracle: re-parses and elaborates the module with tentative
/// declarations to recover widths that Phase A could not resolve.
class TypeOracle {
public:
  /// Wraps @a moduleBody in a module, appends the tentative declarations and
  /// elaborates it. Unknown modules are ignored. @a preamble holds
  /// compilation-unit declarations (such as packages) and is emitted before
  /// the synthesized module.
  OracleResult query(std::string_view moduleBody,
                     const std::vector<TentativeDecl>& tentative,
                     std::string_view preamble = {}) const;

  /// Elaborates an already complete module text and returns the bit width of
  /// each named member of its top instances.
  static OracleResult elaborateWidths(std::string_view moduleText,
                                      const std::vector<std::string>& names);

  /// Builds and elaborates a parameter probe module:
  /// `module __mhdlc_probe; <params>; logic [<rangeText>] <name>; ... endmodule`
  /// Used by parameter tracing to fold IB module widths with slang when every
  /// parameter value is concrete.
  struct ProbeParam {
    std::string name;
    std::string valueExpr;
  };
  struct ProbeDecl {
    std::string name;
    /// Range text without brackets, e.g. "C-1:0". Empty means scalar.
    std::string rangeText;
  };
  static OracleResult probeWidths(const std::vector<ProbeParam>& params,
                                  const std::vector<ProbeDecl>& decls);
};

/// Result of folding one constant expression through slang.
struct ConstantValueResult {
  bool ok = false;
  std::optional<int64_t> value;
  std::string error;
  std::string context;
};

/// Constant-value oracle: elaborates a probe module containing the module's
/// packages, typedefs and function definitions plus one localparam initialized
/// to the expression text, then reads the parameter's elaborated value.
class ConstantValueOracle {
public:
  static ConstantValueResult evaluate(std::string_view moduleBody,
                                      std::string_view exprText);
  /// Same as above, with compilation-unit declarations (@a preamble, such as
  /// package declarations) emitted before the synthesized probe module.
  static ConstantValueResult evaluate(std::string_view preamble,
                                      std::string_view moduleBody,
                                      std::string_view exprText);
};

} // namespace mhdlc::infer
