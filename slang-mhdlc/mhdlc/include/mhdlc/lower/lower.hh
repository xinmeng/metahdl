#pragma once

#include <string>

#include "mhdlc/infer/infer.hh"
#include "mhdlc/options.hh"
#include "slang/syntax/AllSyntax.h"

namespace mhdlc::lower {

/// Lowers an inferred MetaHDL module to SystemVerilog text (W4a: Tasks 27-29).
///
/// The output is deterministic: ports are grouped input, output, inout,
/// interface and sorted by name inside each group; synthesized declarations are
/// sorted by name; no timestamps or source paths are embedded.
std::string lowerToSystemVerilog(const slang::syntax::MetaHDLModuleSyntax& unit,
                                 const infer::InferredModule& inferred,
                                 const Options& opt);

/// Verilog-2001 lowering. Implemented by W4b (Task 32); calling it in W4a
/// throws std::runtime_error.
std::string lowerToVerilog(const slang::syntax::MetaHDLModuleSyntax& unit,
                           const infer::InferredModule& inferred,
                           const Options& opt);

} // namespace mhdlc::lower
