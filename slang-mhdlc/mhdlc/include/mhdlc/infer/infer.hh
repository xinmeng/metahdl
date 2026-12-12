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

/// How a signal is driven. W4b2 (Verilog-2001 output) uses it to choose
/// between `wire` and `reg`; the SystemVerilog emitter ignores it.
enum class DriverKind {
  /// No driver at all (input ports, unused outputs).
  None,
  /// Only continuous assignments or instance output/inout connections, which
  /// require a net.
  Continuous,
  /// Only procedural blocks (always/initial/final), ff/fsm blocks or
  /// subroutine bodies, which require a variable.
  Procedural,
  /// Both kinds. Verilog-2001 has no type that can be both a wire and a reg,
  /// so W4b2 reports `mhdl::verilog-unsupported` instead of emitting invalid
  /// code.
  Mixed,
};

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
  /// Packed range text without outer brackets (`15:8`, `0:7`, `W - 1:0`)
  /// when the declaration spells out packed ranges. Multi-dimensional packed
  /// declarations and inferred MDA select bases keep every dimension joined by
  /// `][` (`1:0][2:0][3:0][4:0`), matching PortInfo.widthExpr. Lowering wraps
  /// the text once in brackets.
  std::string declaredRangeText;
  /// Unpacked/declarator dimension text in source order, bracket-inclusive and
  /// concatenated for multiple dimensions (`[N:0]`, `[3:0][7:0]`), copied from
  /// the matching DeclIR. This is storage shape, not packed width; lowering
  /// emits it after the signal name. Empty when there are none.
  std::string unpackedDimsText;
  /// True when the width comes from an explicit declaration and is fixed.
  bool widthExplicit = false;
  /// True when the matching declaration has a declarator initializer. Such a
  /// declaration provides its own storage, so the signal is never a port and
  /// is printed verbatim instead of being synthesized in the declaration
  /// section (I1).
  bool hasInitializer = false;
  /// True when the matching declaration lives inside a pass-through generate
  /// construct. The construct is printed verbatim, so the signal is never a
  /// port and is not emitted in the module declaration section.
  bool inGenerate = false;
  bool explicitDirection = false;
  bool isInterface = false;
  /// True when the signal carries a named or inline struct/union/enum type.
  bool isTyped = false;
  std::string typeName;    // typedef name; empty for inline types
  std::string typePackage; // package owning typeName
  /// Source type text for lowering (`frame_s`, `struct packed { ... }`).
  std::string typeText;
  IbTypeKind typeKind = IbTypeKind::Unknown;
  /// Driver kind from the net graph (W4b2 wire/reg classification).
  DriverKind driverKind = DriverKind::None;
  slang::SourceLocation location;
};

/// A port of the inferred module.
struct InferredPort {
  std::string name;
  mhdlc::PortInfo info;
  std::vector<std::string> drivers;
  std::vector<std::string> sinks;
  /// Driver kind copied from the matching InferredSignal.
  DriverKind driverKind = DriverKind::None;
};

/// One MetaHDL instance after W3 connection-rule expansion.
///
/// Lowering (W4) must not re-derive rule semantics or parameter substitution,
/// so the resolved connections of `resolveInstances` are retained here. The
/// connection list contains every port of the instantiated module (in module
/// declaration order) with defaults, explicit connections and `x_ +` /
/// `+ _22` / regex rules already applied. Pointer members reference the CST
/// owned by the caller of `inferModule`.
struct InferredInstance {
  std::string moduleName;
  /// Explicit instance name as written; empty when the source omitted it.
  std::string instanceName;
  /// False when ModuleDB could not resolve the module. Lowering reports this
  /// as a fatal `mhdl::lower.unknown-module` diagnostic instead of emitting
  /// unresolved MetaHDL syntax.
  bool moduleFound = false;
  std::vector<InstanceConnection> connections;
  const slang::syntax::MetaHDLInstanceSyntax* syntax = nullptr;
  const slang::syntax::DataDeclarationSyntax* declaration = nullptr;
  const slang::syntax::ParameterValueAssignmentSyntax* parameters = nullptr;
  slang::SourceLocation location;
};

/// One interface instance declared as `if_type #(...) name();` in a .mhdl
/// module body (M2 Task 4). Lowering emits it before the first module
/// instance; interface ports never connect through the net graph.
struct InferredInterfaceInstance {
  std::string interfaceName;
  std::string instanceName;
  /// Array range inner text derived from the module interface port that
  /// connects to this instance, after substituting the module instance's
  /// parameters (`7:0`). Empty for a scalar interface instance, including one
  /// no port uses.
  std::string arrayRange;
  const slang::syntax::ParameterValueAssignmentSyntax* parameters = nullptr;
  slang::SourceLocation location;
  /// Declaration CST. Lowering uses it for leading comment trivia; null for a
  /// declaration without a MetaHDL instance node.
  const slang::syntax::MetaHDLInstanceSyntax* syntax = nullptr;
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
  /// Packages that typed ports/signals depend on, sorted and deduplicated.
  /// Lowering emits one `import <package>::*;` per entry (Task 3).
  std::vector<std::string> packageImports;
  /// Instances in source order with their expanded connections (Task 30).
  /// Interface instances are stored separately in @c interfaceInstances and
  /// never appear here.
  std::vector<InferredInstance> instances;
  /// Interface instances declared in the source, in source order (Task 4).
  std::vector<InferredInterfaceInstance> interfaceInstances;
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
