#pragma once

#include "mhdlc/options.hh"

namespace mhdlc {

/// Runs the compiler mode over Options::files.
///
/// M0 only extracts module interfaces from SystemVerilog IP files; a MetaHDL
/// source is reported as not implemented. Returns 0 on success and 1 on
/// compilation errors. Throws UsageError for invalid inputs (main maps that to
/// exit code 2).
int runCompiler(const Options& opt);

} // namespace mhdlc
