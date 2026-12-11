#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "mhdlc/infer/diagnostics.hh"
#include "mhdlc/infer/fsm_check.hh"
#include "mhdlc/infer/ir.hh"
#include "mhdlc/infer/net_graph.hh"
#include "mhdlc/infer/width.hh"
#include "mhdlc/module_db.hh"
#include "slang/syntax/AllSyntax.h"
#include "slang/text/SourceLocation.h"

namespace mhdlc::infer {

/// A module-level signal after direction (and later width) inference.
struct InferredSignal {
  std::string name;
  mhdlc::PortDir direction = mhdlc::PortDir::NonPort;
  /// Deterministic, human-readable source locations ("<offset>") of the
  /// drivers/sinks of this signal, sorted and deduplicated.
  std::vector<std::string> drivers;
  std::vector<std::string> sinks;
  /// Width in bits (Phase A, later joined with the slang oracle).
  WidthExpr width;
  /// True when the width comes from an explicit declaration and is fixed.
  bool widthExplicit = false;
  bool explicitDirection = false;
  bool isInterface = false;
  slang::SourceLocation location;
};

/// A port of the inferred module.
struct InferredPort {
  std::string name;
  mhdlc::PortInfo info;
  std::vector<std::string> drivers;
  std::vector<std::string> sinks;
};

/// Statistics about the slang type oracle (Phase B) round trips.
struct InferenceStats {
  /// Total number of Phase A fixed-point rounds run (all invocations).
  int phaseARounds = 0;
  /// Number of oracle queries issued (at most 8).
  int oracleRounds = 0;
  /// True when the oracle produced widths for at least one query.
  bool usedOracle = false;
  /// True when the oracle reported a parse/elaboration failure.
  bool oracleFailed = false;
};

/// Result of inferring one MetaHDL module.
struct InferredModule {
  /// Interface of the module after inference. Ports and parameters are sorted
  /// by name (ports) / declaration order (parameters).
  mhdlc::ModuleInterface iface;
  /// Every module-level signal, sorted by name.
  std::vector<InferredSignal> signals;
  /// Ports only, sorted by name.
  std::vector<InferredPort> ports;
  /// Checked FSM blocks, in source order.
  std::vector<FsmInfo> fsms;
  /// Structured diagnostics, sorted by source location. Inference never throws
  /// for user errors; callers decide how to report them.
  std::vector<Diagnostic> diagnostics;
  /// The module IR the result was built from (moved out of the pipeline).
  ModuleIR ir;
  /// True when `metahdl + portchk;` was in effect.
  bool portCheck = false;
  /// Type-oracle usage information.
  InferenceStats stats;

  const InferredSignal* findSignal(std::string_view name) const;
  const InferredPort* findPort(std::string_view name) const;
};

/// Runs the inference engine over an implicit MetaHDL module body.
///
/// This is the W3 entry point consumed by W4 lowering. ModuleDB is queried for
/// instantiated module interfaces; missing modules produce a warning and are
/// treated as opaque.
InferredModule inferModule(const slang::syntax::MetaHDLModuleSyntax& unit,
                           const std::string& moduleName, const mhdlc::ModuleDB& db);

} // namespace mhdlc::infer
