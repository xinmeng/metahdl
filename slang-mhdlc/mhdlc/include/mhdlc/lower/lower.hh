#pragma once

#include <stdexcept>
#include <string>
#include <utility>

#include "mhdlc/infer/infer.hh"
#include "mhdlc/options.hh"
#include "slang/syntax/AllSyntax.h"
#include "slang/text/SourceLocation.h"

namespace mhdlc::lower {

/// A fatal lowering diagnostic.
///
/// Lowering produces text only, so input that cannot be lowered faithfully is
/// reported by throwing `LowerError` instead of emitting unresolved source.
/// `code` is a stable identifier of the form `mhdl::lower.<kind>`; W5 renders
/// it through the slang diagnostic engine before writing output.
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
/// synthesized declarations are sorted by name; no timestamps or source paths
/// are embedded.
std::string lowerToSystemVerilog(const slang::syntax::MetaHDLModuleSyntax& unit,
                                 const infer::InferredModule& inferred,
                                 const Options& opt);

/// Verilog-2001 lowering. Implemented by W4b (Task 32); calling it in W4a
/// throws std::runtime_error.
std::string lowerToVerilog(const slang::syntax::MetaHDLModuleSyntax& unit,
                           const infer::InferredModule& inferred,
                           const Options& opt);

} // namespace mhdlc::lower
