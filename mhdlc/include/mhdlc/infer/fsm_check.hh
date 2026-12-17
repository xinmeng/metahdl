#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "mhdlc/infer/diagnostics.hh"
#include "mhdlc/infer/ir.hh"
#include "mhdlc/infer/width.hh"
#include "slang/text/SourceLocation.h"

namespace mhdlc::infer {

/// One state of a MetaHDL FSM after graph construction.
struct FsmStateInfo {
  std::string name;
  slang::SourceLocation location;
  /// Labels of all `goto` statements in the state body, in source order.
  std::vector<std::string> targets;
  bool unreachable = false;
  bool dead = false;
};

/// Result of checking one `fsm` / `fsm_nc` block.
struct FsmInfo {
  std::string name;
  /// True for `fsm_nc` (no sequential part is generated).
  bool nonSequential = false;
  /// True when `metahdl + relaxedfsm;` (the default) was in effect.
  bool relaxed = true;
  /// States in declaration order, including unreachable/dead ones.
  std::vector<FsmStateInfo> states;
  /// One-hot state encoding width: exactly the number of states.
  WidthExpr stateWidth;
  slang::SourceLocation location;
  /// Generate loop iteration this FSM belongs to (M2 A2); null/`-1` for a
  /// module-level FSM.
  const GenerateNodeIR* generateNode = nullptr;
  int64_t generateIteration = -1;
};

/// Checks every `fsm` / `fsm_nc` block of @a ir (spec 5.6).
///
/// `relaxedfsm` is an EVAR: each block uses the value in effect at its source
/// position (default true), so one module can mix strict and relaxed blocks.
///
/// - dead states (no outgoing goto) and unreachable states (no incoming goto)
///   are warnings when relaxedfsm is true and errors otherwise;
/// - duplicate state labels and unknown goto targets are always errors.
///
/// The returned info is in source order and feeds FSM lowering; diagnostics are
/// appended to @a diagnostics.
std::vector<FsmInfo> checkFsms(const ModuleIR& ir,
                               std::vector<Diagnostic>& diagnostics);

} // namespace mhdlc::infer
