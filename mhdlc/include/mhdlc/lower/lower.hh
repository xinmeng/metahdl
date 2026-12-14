#pragma once

#include <cstddef>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "mhdlc/infer/infer.hh"
#include "mhdlc/options.hh"
#include "slang/syntax/AllSyntax.h"
#include "slang/text/SourceLocation.h"

namespace slang {
class SourceManager;
} // namespace slang

namespace mhdlc::lower {

/// Source layout of one MetaHDL file's `include directives, consumed by the
/// preserve include mode (`metahdl include_mode preserve;`).
///
/// @c root is the buffer of the main source file. Events are listed in
/// processing order (a parent include precedes the includes written in its
/// file). Under preserve, top-level directives are replayed at the top of the
/// generated output and members from the buffers they pulled in are dropped,
/// so downstream tools expand the includes on their own.
struct IncludeLayout {
  struct Event {
    /// Directive offset in @c owner.
    size_t offset = 0;
    std::string text;
    /// Comment lines directly above the directive, replayed with it.
    std::string leading;
    /// Buffer containing the directive (root for a top-level include).
    slang::BufferID owner;
    /// Buffer of the included file; invalid when it was not opened.
    slang::BufferID buffer;
  };

  slang::BufferID root;
  std::vector<Event> events;
};

/// A fatal lowering diagnostic.
///
/// Lowering produces text only, so input that cannot be lowered faithfully is
/// reported by throwing `LowerError` instead of emitting unresolved source.
/// `code` is a stable identifier of the form `mhdl::lower.<kind>` (or
/// `mhdl::verilog-unsupported` for Verilog-2001 input that has no faithful
/// translation); W5 renders it through the slang diagnostic engine before
/// writing output.
struct Diagnostic {
  std::string code;
  std::string message;
  slang::SourceLocation location;
};

/// Thrown for a fatal lowering diagnostic (unknown instance module, missing
/// inference data, ...).
class LowerError : public std::runtime_error {
public:
  explicit LowerError(Diagnostic diagnostic) :
      std::runtime_error(diagnostic.message), diagnostic_(std::move(diagnostic)) {}

  const Diagnostic& diagnostic() const noexcept { return diagnostic_; }

private:
  Diagnostic diagnostic_;
};

/// Lowers an inferred MetaHDL module to SystemVerilog text (Tasks 27-31).
///
/// The output is deterministic: the module header and the port declarations use
/// one global alphabetical port list (legacy mhdlc symbol-table order);
/// synthesized declarations are sorted by name; no timestamps are embedded.
///
/// When @a sourceManager is provided and `Options::lineDirective` (`-CL`) is
/// enabled, source mapping is emitted (`Options::noLineDirective`/`-L`
/// overrides it):
/// - the declaration section is preceded by
///   `` `line 1 "<source>" 0`` and every lowered ff/fsm/instance chunk by
///   `` `line <node-start-line> "<source>" 0``, so each generated construct
///   maps 1:1 to the `.mhdl` line it came from;
/// - an unmodified member following a synthesized chunk is anchored at its
///   own first token.
/// The source path is the driver-resolved buffer name. Without a source
/// manager, or by default (no `-CL`), neither directives nor comments are
/// emitted.
std::string lowerToSystemVerilog(const slang::syntax::MetaHDLModuleSyntax& unit,
                                 const infer::InferredModule& inferred,
                                 const Options& opt,
                                 const slang::SourceManager* sourceManager = nullptr,
                                 const IncludeLayout* includeLayout = nullptr);

/// Verilog-2001 lowering (Task 32).
///
/// Shares the SystemVerilog emitter and switches the dialect: `logic` becomes
/// `wire`/`reg` by driver kind, `always_comb`/`always_ff` become `always`,
/// FSM state constants become `localparam`s and `unique`/`priority` case
/// modifiers follow `Options::caseModifier`.
///
/// Throws `LowerError` with code `mhdl::verilog-unsupported` (carrying the
/// source location of the offending construct) before producing any output
/// when the module uses a construct Verilog-2001 cannot represent faithfully
/// (interface ports, user-defined types, mixed procedural/continuous drivers,
/// unnamed-block declarations, and any member the emitter cannot translate).
std::string lowerToVerilog(const slang::syntax::MetaHDLModuleSyntax& unit,
                           const infer::InferredModule& inferred,
                           const Options& opt,
                           const slang::SourceManager* sourceManager = nullptr,
                           const IncludeLayout* includeLayout = nullptr);

} // namespace mhdlc::lower
