#include "mhdlc/driver/metahdl_vars.hh"

#include <algorithm>
#include <cctype>
#include <string>

namespace mhdlc {
namespace {

using namespace slang::syntax;

enum class VariableKind {
  StringMvar,
  BoolMvar,
  IntMvar,
  StringEvar,
  BoolEvar,
  EnumMvar,
};

std::optional<VariableKind> variableKind(std::string_view name) {
  if (name == "modname")
    return VariableKind::StringMvar;
  if (name == "outfile")
    return VariableKind::StringMvar;
  if (name == "portchk")
    return VariableKind::BoolMvar;
  if (name == "hierachydepth")
    return VariableKind::IntMvar;
  if (name == "clock")
    return VariableKind::StringEvar;
  if (name == "reset")
    return VariableKind::StringEvar;
  if (name == "relaxedfsm")
    return VariableKind::BoolEvar;
  if (name == "exitonwarning")
    return VariableKind::BoolEvar;
  if (name == "exitonlintwarning")
    return VariableKind::BoolEvar;
  if (name == "annotate_macro")
    return VariableKind::BoolEvar;
  if (name == "include_mode")
    return VariableKind::EnumMvar;
  return std::nullopt;
}

bool isBooleanKind(VariableKind kind) {
  return kind == VariableKind::BoolMvar || kind == VariableKind::BoolEvar;
}

void addDiagnostic(std::vector<ControlDiagnostic>& diagnostics, std::string code,
                   std::string message, slang::SourceLocation location) {
  diagnostics.push_back(
      ControlDiagnostic{ControlSeverity::Warning, std::move(code), std::move(message), location});
}

/// Extracts a scalar spelling from a control value expression. Macro expansion
/// happens in the preprocessor, so identifiers and literals are what reach the
/// parser in practice.
std::optional<std::string> scalarText(const ExpressionSyntax& expression) {
  switch (expression.kind) {
    case SyntaxKind::IdentifierName:
      return std::string(expression.as<IdentifierNameSyntax>().identifier.valueText());
    case SyntaxKind::StringLiteralExpression:
      return std::string(expression.as<LiteralExpressionSyntax>().literal.valueText());
    case SyntaxKind::IntegerLiteralExpression:
      return std::string(expression.as<LiteralExpressionSyntax>().literal.valueText());
    case SyntaxKind::ParenthesizedExpression:
      return scalarText(*expression.as<ParenthesizedExpressionSyntax>().expression);
    case SyntaxKind::UnaryMinusExpression: {
      auto& unary = expression.as<PrefixUnaryExpressionSyntax>();
      auto operand = scalarText(*unary.operand);
      if (!operand)
        return std::nullopt;
      return "-" + *operand;
    }
    default:
      return std::nullopt;
  }
}

std::optional<int64_t> integerValue(std::string_view text) {
  std::string digits;
  for (char c : text) {
    if (c == '_')
      continue;
    if (!std::isdigit(static_cast<unsigned char>(c)) && c != '-')
      return std::nullopt;
    digits.push_back(c);
  }
  if (digits.empty() || digits == "-")
    return std::nullopt;
  try {
    return std::stoll(digits);
  }
  catch (...) {
    return std::nullopt;
  }
}

std::optional<bool> booleanValue(std::string_view text) {
  if (text == "true" || text == "1")
    return true;
  if (text == "false" || text == "0")
    return false;
  return std::nullopt;
}

void recordBoolean(BooleanControlTimeline* timeline, slang::SourceLocation location, bool value,
                   size_t order) {
  if (timeline)
    timeline->record(location, value, order);
}

} // namespace

void BooleanControlTimeline::record(slang::SourceLocation location, bool value, size_t order) {
  events_.push_back(BooleanControlEvent{location, value, order});
  finalValue_ = value;
}

bool BooleanControlTimeline::valueAt(slang::SourceLocation location, bool fallback) const {
  if (!location.valid() || events_.empty())
    return finalValue(fallback);

  const BooleanControlEvent* selected = nullptr;
  bool sameBuffer = false;
  for (const auto& event : events_) {
    if (!event.location.valid() || event.location.buffer() != location.buffer())
      continue;
    sameBuffer = true;
    if (event.location.offset() <= location.offset() &&
        (!selected || event.location.offset() >= selected->location.offset()))
      selected = &event;
  }

  if (!sameBuffer)
    return finalValue(fallback);
  if (selected)
    return selected->value;
  return fallback;
}

bool MetaHDLVariables::warningIsFatal(slang::SourceLocation location) const {
  return exitOnWarning.valueAt(location, false);
}

bool MetaHDLVariables::lintWarningIsFatal(slang::SourceLocation location) const {
  return exitOnLintWarning.valueAt(location, false);
}

bool MetaHDLVariables::isLintDiagnostic(std::string_view code) {
  return code == "mhdl::infer.portchk" || code == "mhdl::infer.multi-driver";
}

MetaHDLVariables parseMetaHDLVariables(const MetaHDLModuleSyntax& unit,
                                       std::string_view defaultName) {
  MetaHDLVariables result;
  result.modname = std::string(defaultName);
  result.outfile = std::string(defaultName);

  size_t order = 0;
  for (const auto* member : unit.members) {
    if (!member)
      continue;
    ++order;

    if (member->kind == SyntaxKind::MetaHDLMessageStatement) {
      auto& message = member->as<MetaHDLMessageStatementSyntax>();
      ControlMessage parsedMessage{std::string(message.text.rawText()),
                                   message.keyword.location()};
      result.actions.push_back(ControlAction{ControlActionKind::Message, parsedMessage.text,
                                             parsedMessage.location});
      result.messages.push_back(std::move(parsedMessage));
      continue;
    }

    if (member->kind == SyntaxKind::MetaHDLExitStatement) {
      const slang::SourceLocation location =
          member->as<MetaHDLExitStatementSyntax>().exitKeyword.location();
      if (!result.exit)
        result.exit = ControlExit{location};
      result.actions.push_back(ControlAction{ControlActionKind::Exit, {}, location});
      continue;
    }

    if (member->kind != SyntaxKind::MetaHDLControlStatement)
      continue;

    auto& control = member->as<MetaHDLControlStatementSyntax>();
    const std::string name(control.name.valueText());
    const std::optional<VariableKind> kind = variableKind(name);
    if (!kind) {
      addDiagnostic(result.diagnostics, "mhdl::driver.unknown-control",
                    "unknown MetaHDL control variable '" + name + "'",
                    control.name.location());
      continue;
    }

    const bool hasOperator = control.op.kind == slang::parsing::TokenKind::Plus ||
                             control.op.kind == slang::parsing::TokenKind::Minus;
    // The `=` is optional in the legacy spelling: `metahdl var value;`.
    const bool hasAssignment =
        control.equals.kind == slang::parsing::TokenKind::Equals || control.value != nullptr;

    // `metahdl name;` is accepted by the parser but has no effect (legacy
    // reported a warning; keeping it quiet avoids noise in existing fixtures).
    if (!hasOperator && !hasAssignment)
      continue;

    const auto failType = [&](std::string_view expected) {
      addDiagnostic(result.diagnostics, "mhdl::driver.control-type",
                    "control variable '" + name + "' requires " + std::string(expected) +
                        " value; assignment ignored",
                    control.name.location());
    };

    if (hasOperator) {
      if (!isBooleanKind(*kind)) {
        failType(*kind == VariableKind::EnumMvar ? "an inline|preserve" : "a boolean");
        continue;
      }
      const bool value = control.op.kind == slang::parsing::TokenKind::Plus;
      if (*kind == VariableKind::BoolMvar) {
        if (name == "portchk")
          result.portCheck = value;
      }
      else {
        if (name == "relaxedfsm")
          result.relaxedFsm = value;
        else if (name == "exitonwarning")
          recordBoolean(&result.exitOnWarning, control.name.location(), value, order);
        else if (name == "exitonlintwarning")
          recordBoolean(&result.exitOnLintWarning, control.name.location(), value, order);
        else if (name == "annotate_macro")
          recordBoolean(&result.annotateMacro, control.name.location(), value, order);
      }
      continue;
    }

    if (!control.value) {
      failType("a scalar");
      continue;
    }

    const std::optional<std::string> text = scalarText(*control.value);
    if (!text) {
      failType("a scalar");
      continue;
    }

    // The bare `default` keyword (`metahdl var default;`, also accepted with
    // `=`) restores the compiler default. A quoted "default" string stays an
    // ordinary value.
    if (*text == "default" &&
        control.value->kind == SyntaxKind::IdentifierName) {
      switch (*kind) {
        case VariableKind::StringMvar:
        case VariableKind::StringEvar:
          if (name == "modname")
            result.modname = std::string(defaultName);
          else if (name == "outfile")
            result.outfile = std::string(defaultName);
          else if (name == "clock")
            result.clock = "clock";
          else if (name == "reset")
            result.reset = "reset_n";
          break;
        case VariableKind::BoolMvar:
        case VariableKind::BoolEvar:
          if (name == "portchk")
            result.portCheck = false;
          else if (name == "relaxedfsm")
            result.relaxedFsm = true;
          else if (name == "exitonwarning")
            recordBoolean(&result.exitOnWarning, control.name.location(), false, order);
          else if (name == "exitonlintwarning")
            recordBoolean(&result.exitOnLintWarning, control.name.location(), false, order);
          // annotate_macro resets to the command-line default, which only
          // lowering knows; its IR control carries the reset.
          break;
        case VariableKind::EnumMvar:
          // Validated spelling; lowering falls back to the command-line
          // default when the final IR assignment is `default`.
          break;
        case VariableKind::IntMvar:
          result.hierarchyDepth = 300;
          break;
      }
      continue;
    }

    switch (*kind) {
      case VariableKind::StringMvar:
      case VariableKind::StringEvar: {
        if (text->empty()) {
          addDiagnostic(result.diagnostics, "mhdl::driver.control-value",
                        "control variable '" + name + "' must not be empty", control.name.location());
          break;
        }
        if (name == "modname")
          result.modname = *text;
        else if (name == "outfile")
          result.outfile = *text;
        else if (name == "clock")
          result.clock = *text;
        else if (name == "reset")
          result.reset = *text;
        break;
      }
      case VariableKind::BoolMvar:
      case VariableKind::BoolEvar: {
        const std::optional<bool> value = booleanValue(*text);
        if (!value) {
          addDiagnostic(result.diagnostics, "mhdl::driver.control-value",
                        "control variable '" + name + "' requires true/false/1/0, got '" + *text +
                            "'",
                        control.name.location());
          break;
        }
        if (name == "portchk")
          result.portCheck = *value;
        else if (name == "relaxedfsm")
          result.relaxedFsm = *value;
        else if (name == "exitonwarning")
          recordBoolean(&result.exitOnWarning, control.name.location(), *value, order);
        else if (name == "exitonlintwarning")
          recordBoolean(&result.exitOnLintWarning, control.name.location(), *value, order);
        else if (name == "annotate_macro")
          recordBoolean(&result.annotateMacro, control.name.location(), *value, order);
        break;
      }
      case VariableKind::EnumMvar: {
        // Module-wide setting: lowering reads the last assignment from the
        // IR; the driver only validates the spelling here.
        if (*text != "inline" && *text != "preserve") {
          addDiagnostic(result.diagnostics, "mhdl::driver.control-value",
                        "control variable '" + name +
                            "' requires inline|preserve, got '" + *text + "'",
                        control.name.location());
        }
        break;
      }
      case VariableKind::IntMvar: {
        const std::optional<int64_t> value = integerValue(*text);
        if (!value || *value <= 0) {
          addDiagnostic(result.diagnostics, "mhdl::driver.control-value",
                        "control variable 'hierachydepth' requires a positive integer, got '" +
                            *text + "'",
                        control.name.location());
          break;
        }
        result.hierarchyDepth = *value;
        break;
      }
    }
  }

  std::stable_sort(result.diagnostics.begin(), result.diagnostics.end(),
                   [](const ControlDiagnostic& a, const ControlDiagnostic& b) {
                     if (a.location.valid() != b.location.valid())
                       return a.location.valid();
                     if (a.location.valid() && a.location.buffer() != b.location.buffer())
                       return a.location.buffer() < b.location.buffer();
                     if (a.location.valid() && a.location.offset() != b.location.offset())
                       return a.location.offset() < b.location.offset();
                     return a.code < b.code;
                   });
  return result;
}

} // namespace mhdlc
