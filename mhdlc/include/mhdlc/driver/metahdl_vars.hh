#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "slang/syntax/AllSyntax.h"
#include "slang/text/SourceLocation.h"

namespace mhdlc {

enum class ControlSeverity { Warning, Error };

/// A diagnostic produced while interpreting `metahdl` user control statements.
struct ControlDiagnostic {
  ControlSeverity severity = ControlSeverity::Warning;
  std::string code;
  std::string message;
  slang::SourceLocation location;
};

/// A `metahdl message "text";` statement, kept in source order.
struct ControlMessage {
  std::string text;
  slang::SourceLocation location;
};

/// A `metahdl exit;` statement. The driver must stop with exit code 1 before
/// producing any output for the module.
struct ControlExit {
  slang::SourceLocation location;
};

/// Source-ordered control action (`message` or `exit`). The driver walks this
/// list so messages after an `exit` are not printed.
enum class ControlActionKind { Message, Exit };

struct ControlAction {
  ControlActionKind kind = ControlActionKind::Message;
  std::string text;
  slang::SourceLocation location;
};

/// One assignment of a boolean EVAR, used to answer "was this warning fatal at
/// the point where it was emitted?" (the manual defines EVAR scope as starting
/// at the assignment).
struct BooleanControlEvent {
  slang::SourceLocation location;
  bool value = false;
  size_t order = 0;
};

/// Position-sensitive boolean EVAR timeline.
class BooleanControlTimeline {
public:
  void record(slang::SourceLocation location, bool value, size_t order);

  /// Value in effect at @a location. Locations in a different buffer (e.g. an
  /// include file) cannot be compared with the module timeline, so the final
  /// value is used for them. An invalid location also uses the final value.
  bool valueAt(slang::SourceLocation location, bool fallback) const;

  bool finalValue(bool fallback) const { return finalValue_.value_or(fallback); }

private:
  std::vector<BooleanControlEvent> events_;
  std::optional<bool> finalValue_;
};

/// Parsed MVAR/EVAR values of one MetaHDL module.
///
/// MVARs (modname, outfile, portchk, hierachydepth) apply to the whole module
/// and the last assignment wins. EVARs (clock, reset, relaxedfsm,
/// exitonwarning, exitonlintwarning) take effect from their assignment; the
/// timelines retain that position information for warnings.
struct MetaHDLVariables {
  std::string modname;
  std::string outfile;
  bool portCheck = false;
  int64_t hierarchyDepth = 300;
  std::string clock = "clock";
  std::string reset = "reset_n";
  bool relaxedFsm = true;

  std::vector<ControlMessage> messages;
  std::optional<ControlExit> exit;
  /// All message/exit actions in source order (the driver uses this one).
  std::vector<ControlAction> actions;
  std::vector<ControlDiagnostic> diagnostics;

  BooleanControlTimeline exitOnWarning;
  BooleanControlTimeline exitOnLintWarning;
  BooleanControlTimeline annotateMacro;

  /// True when a warning at @a location must become a fatal exit.
  bool warningIsFatal(slang::SourceLocation location) const;

  /// True when a lint warning at @a location must become a fatal exit.
  bool lintWarningIsFatal(slang::SourceLocation location) const;

  /// True when the given diagnostic code belongs to the lint warning class
  /// (port validation and multiple-driver findings, per the manual).
  static bool isLintDiagnostic(std::string_view code);
};

/// Parses every `metahdl` control statement of @a unit in source order.
///
/// @a defaultName is the file base name used for modname/outfile defaults.
/// Unknown variables and assignments with the wrong type produce warning
/// diagnostics in @c MetaHDLVariables::diagnostics; they do not throw.
MetaHDLVariables parseMetaHDLVariables(const slang::syntax::MetaHDLModuleSyntax& unit,
                                       std::string_view defaultName);

} // namespace mhdlc
