#pragma once

#include "mhdlc/options.hh"

namespace mhdlc {

/// Dispatches `design-analysis-mode` to the slang_mhdlc_py Python package.
///
/// On POSIX this execs the interpreter directly, so the subprocess inherits
/// signals and the caller observes the package's exit code. Returns the
/// subprocess exit code only when the interpreter could not be started.
int runDesignAnalysis(const Options& opt);

} // namespace mhdlc
