#pragma once

#include <string>
#include <vector>

#include "slang/text/SourceLocation.h"

namespace mhdlc::infer {

/// Severity of a structured inference diagnostic.
enum class Severity { Error, Warning, Note };

/// A structured diagnostic produced by the inference engine.
///
/// Inference code returns these instead of printing; driver / test code decides
/// how to render them and which severities are fatal. @c code is a stable
/// identifier of the form "mhdl::infer.<kind>" so callers can match on it
/// without depending on the message text.
struct Diagnostic {
  Severity severity = Severity::Error;
  std::string code;
  std::string message;
  slang::SourceLocation location;
  /// Position of the construct that triggered the diagnostic when it differs
  /// from @c location (a width conflict is reported on the declaration but
  /// applies at the assignment). EVAR controls such as exitonwarning are
  /// evaluated here when valid.
  slang::SourceLocation controlLocation;

  static Diagnostic error(std::string code, std::string message,
                          slang::SourceLocation location = {});
  static Diagnostic warning(std::string code, std::string message,
                            slang::SourceLocation location = {});

  bool isError() const { return severity == Severity::Error; }

  bool operator==(const Diagnostic&) const = default;
};

/// Sorts diagnostics by source location, then code and message, so callers get
/// deterministic output regardless of traversal order. Diagnostics without a
/// valid location sort last.
void sortDiagnostics(std::vector<Diagnostic>& diagnostics);

/// Returns true when any diagnostic has Error severity.
bool hasErrors(const std::vector<Diagnostic>& diagnostics);

} // namespace mhdlc::infer
