#pragma once

#include "mhdlc/options.hh"

namespace mhdlc {

/// Runs the compiler mode over Options::files.
///
/// `.mhdl` inputs go through the MetaHDL preprocessor/parser, dependency
/// resolution, inference and lowering; the generated `.sv`/`.v` file is written
/// below Options::outputBase with the `-mb` directory structure mirrored.
/// `.v/.sv` inputs contribute their module interfaces (and are copied with
/// `-C`). Diagnostics are aggregated with source locations and independent
/// inputs keep compiling after a failure.
///
/// Returns 0 on success and 1 on compilation / diagnostic errors. Throws
/// UsageError for invalid command-line inputs (main maps that to exit code 2).
int runCompiler(const Options& opt);

} // namespace mhdlc
