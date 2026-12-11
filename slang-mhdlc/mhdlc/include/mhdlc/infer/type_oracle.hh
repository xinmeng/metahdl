#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "mhdlc/infer/diagnostics.hh"
#include "mhdlc/infer/width.hh"

namespace mhdlc::infer {

/// A tentative declaration injected into the oracle module text.
struct TentativeDecl {
  std::string name;
  /// Width in bits. Unknown means the mhdlc implicit default (32 bits).
  WidthExpr width;
};

/// Result of one slang elaboration.
struct OracleResult {
  bool ok = false;
  /// Elaborated member widths in bits, keyed by identifier.
  std::map<std::string, int64_t> widths;
  /// First parse/elaboration error code, when @c ok is false.
  std::string error;
};

/// Phase B type oracle: re-parses and elaborates the module with tentative
/// declarations to recover widths that Phase A could not resolve.
class TypeOracle {
public:
  /// Wraps @a moduleBody in a module, appends the tentative declarations and
  /// elaborates it. Unknown modules are ignored.
  OracleResult query(std::string_view moduleBody,
                     const std::vector<TentativeDecl>& tentative) const;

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

} // namespace mhdlc::infer
