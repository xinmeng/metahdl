#include "mhdlc/infer/diagnostics.hh"

#include <algorithm>
#include <tuple>

namespace mhdlc::infer {

Diagnostic Diagnostic::error(std::string code, std::string message,
                             slang::SourceLocation location) {
  return Diagnostic{Severity::Error, std::move(code), std::move(message), location};
}

Diagnostic Diagnostic::warning(std::string code, std::string message,
                               slang::SourceLocation location) {
  return Diagnostic{Severity::Warning, std::move(code), std::move(message), location};
}

void sortDiagnostics(std::vector<Diagnostic>& diagnostics) {
  std::stable_sort(diagnostics.begin(), diagnostics.end(),
                   [](const Diagnostic& lhs, const Diagnostic& rhs) {
                     const bool lhsValid = lhs.location.valid();
                     const bool rhsValid = rhs.location.valid();
                     if (lhsValid != rhsValid)
                       return lhsValid > rhsValid;
                     if (lhsValid && lhs.location != rhs.location)
                       return lhs.location < rhs.location;
                     return std::tie(lhs.code, lhs.message) <
                            std::tie(rhs.code, rhs.message);
                   });
}

bool hasErrors(const std::vector<Diagnostic>& diagnostics) {
  return std::any_of(diagnostics.begin(), diagnostics.end(),
                     [](const Diagnostic& diag) { return diag.isError(); });
}

} // namespace mhdlc::infer
