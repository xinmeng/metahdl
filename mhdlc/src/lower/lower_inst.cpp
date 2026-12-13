#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>
#include <vector>

#include "mhdlc/lower/lower_internal.hh"

namespace mhdlc::lower {

namespace {

using namespace slang::syntax;

constexpr int kModuleIndent = 3;
constexpr int kConnectionIndent = 6;

/// True for expressions whose base is a plain net that a connection regex can
/// legitimately rewrite to nothing. W3 marks such an empty rule result as
/// `unconnected` with an empty net name, but keeps the original expression.
bool isPlainNetExpression(const ExpressionSyntax& expr) {
  switch (expr.kind) {
    case SyntaxKind::IdentifierName:
    case SyntaxKind::IdentifierSelectName:
    case SyntaxKind::ElementSelectExpression:
    case SyntaxKind::ParenthesizedExpression:
      return true;
    default:
      return false;
  }
}

/// Replaces the leading identifier of @a text with @a netName, so a rule that
/// renamed an explicitly connected net is reflected in the printed connection
/// (legacy mhdlc mutates the connected symbol name). Selectors and member
/// accesses after the base identifier are preserved.
std::string renameBase(std::string_view text, std::string_view netName) {
  size_t start = 0;
  while (start < text.size() &&
         (std::isspace(static_cast<unsigned char>(text[start])) != 0 ||
          text[start] == '(')) {
    ++start;
  }
  if (start >= text.size())
    return std::string(text);

  size_t end = start;
  if (text[start] == '\\') {
    // Escaped identifier: the source terminator is whitespace.
    end = start + 1;
    while (end < text.size() && std::isspace(static_cast<unsigned char>(text[end])) == 0)
      ++end;
  }
  else {
    const unsigned char c = static_cast<unsigned char>(text[start]);
    if (std::isalpha(c) == 0 && c != '_' && c != '$')
      return std::string(text);
    end = start + 1;
    while (end < text.size()) {
      const unsigned char next = static_cast<unsigned char>(text[end]);
      if (std::isalnum(next) == 0 && next != '_' && next != '$')
        break;
      ++end;
    }
  }

  std::string result(text.substr(0, start));
  result += netName;
  result += text.substr(end);
  return result;
}

/// Prints one expanded connection expression.
std::string connectionExpression(const infer::InstanceConnection& connection,
                                 const EmitContext& ctx) {
  // A numeric regex replacement is a constant connection; W3 carries the
  // replaced literal text because legacy mhdlc prints the literal itself.
  if (!connection.constantText.empty())
    return connection.constantText;
  if (!connection.expr)
    return mapGeneratedName(ctx, connection.netName);

  const std::string text = generatedExpressionText(*connection.expr, ctx);
  if (connection.netName.empty()) {
    // A regex rule can rewrite a plain net to an empty name; W3 represents
    // that as an unconnected port. Literal and non-lvalue expressions are
    // printed as written.
    if (connection.unconnected && isPlainNetExpression(*connection.expr))
      return {};
    return text;
  }
  const std::string netName = mapGeneratedName(ctx, connection.netName);
  if (text == netName)
    return text;
  return renameBase(text, netName);
}

/// Prints the parameter override list in CST order. Named overrides print as
/// `.P(expr)`; MetaHDL's `P = expr` spelling is a named override and is
/// normalized to the same form. Ordered overrides keep their positional form.
std::string parameterOverrides(
    const slang::syntax::ParameterValueAssignmentSyntax* parameters,
    const EmitContext& ctx) {
  if (!parameters)
    return {};

  std::vector<std::string> parts;
  for (const auto* assignment : parameters->parameters) {
    if (!assignment)
      continue;
    if (assignment->kind == SyntaxKind::NamedParamAssignment) {
      const auto& named = assignment->as<NamedParamAssignmentSyntax>();
      std::string part = ".";
      part += named.name.valueText();
      part += '(';
      if (named.expr)
        part += generatedExpressionText(*named.expr, ctx);
      part += ')';
      parts.push_back(std::move(part));
      continue;
    }

    const auto& ordered = assignment->as<OrderedParamAssignmentSyntax>();
    const ExpressionSyntax* expr = ordered.expr;
    // MetaHDL spells named parameter overrides as `A = 2`; the parser stores
    // them as an assignment expression in an ordered slot.
    if (expr && expr->kind == SyntaxKind::AssignmentExpression) {
      const auto& binary = expr->as<BinaryExpressionSyntax>();
      if (binary.left && binary.left->kind == SyntaxKind::IdentifierName && binary.right) {
        std::string part = ".";
        part += binary.left->as<IdentifierNameSyntax>().identifier.valueText();
        part += '(';
        part += generatedExpressionText(*binary.right, ctx);
        part += ')';
        parts.push_back(std::move(part));
        continue;
      }
    }
    parts.push_back(expr ? generatedExpressionText(*expr, ctx) : std::string());
  }

  std::string result;
  for (size_t i = 0; i < parts.size(); ++i) {
    if (i != 0)
      result += ", ";
    result += parts[i];
  }
  return result;
}

} // namespace

bool isInterfaceInstanceMember(const infer::InferredModule& inferred,
                               const slang::syntax::MemberSyntax& member) {
  for (const auto& instance : inferred.interfaceInstances) {
    // The parenthesized MetaHDL form owns a MetaHDLInstanceSyntax; the
    // brace-less `iface inst;` sugar owns the original data declaration.
    if (instance.syntax == &member || instance.declaration == &member)
      return true;
  }
  return false;
}

void appendInterfaceInstance(std::string& out,
                             const infer::InferredInterfaceInstance& instance,
                             const EmitContext& ctx) {
  std::string text(instance.interfaceName);
  const std::string parameters = parameterOverrides(instance.parameters, ctx);
  if (!parameters.empty()) {
    text += " #(";
    text += parameters;
    text += ')';
  }
  text += ' ';
  text += instance.instanceName;
  if (!instance.arrayRange.empty()) {
    // Derived from the module interface port during inference (Task 5, R4b).
    // The run holds every folded dimension joined by `][`, so one bracket pair
    // wraps it into the real SystemVerilog shape (`bus[0:0][3:0]()`).
    text += '[';
    text += instance.arrayRange;
    text += ']';
  }
  text += "();";
  appendLine(out, kModuleIndent, text);
}

bool isInstanceArray(const infer::InferredInstance& instance) {
  return instance.syntax && !instance.syntax->arrayDims.empty();
}

void appendInstanceBlock(std::string& out, const infer::InferredInstance& instance,
                         std::string_view instanceName, const EmitContext& ctx,
                         int indent) {
  if (!instance.moduleFound) {
    throw LowerError(Diagnostic{"mhdl::lower.unknown-module",
                                "module '" + instance.moduleName +
                                    "' is not in the module database; cannot expand "
                                    "instance connections",
                                instance.location});
  }

  // Interface connections are validated during inference (M2 Tasks 4/5): a
  // resolved connection carries the interface instance name, so it prints as a
  // plain `.port(instance)` for scalar and arrayed ports alike. Verilog-2001
  // has no interfaces at all, so any interface connection is a fatal
  // diagnostic there (validation rejects it before emission).
  //
  // Legacy mhdlc prints connections in the alphabetical order of its port map,
  // independent of the module's declaration order.
  std::vector<const infer::InstanceConnection*> connections;
  connections.reserve(instance.connections.size());
  for (const auto& connection : instance.connections) {
    if (ctx.verilog() && connection.direction == mhdlc::PortDir::Interface) {
      throw LowerError(Diagnostic{
          "mhdl::verilog-unsupported",
          "interface connection '" + instance.moduleName + "." +
              connection.portName + "' cannot be represented in Verilog-2001",
          connection.location});
    }
    connections.push_back(&connection);
  }
  std::stable_sort(connections.begin(), connections.end(),
                   [](const infer::InstanceConnection* a,
                      const infer::InstanceConnection* b) {
                     return a->portName < b->portName;
                   });

  std::string header(instance.moduleName);
  const std::string parameters = parameterOverrides(instance.parameters, ctx);
  if (!parameters.empty()) {
    header += " #(";
    header += parameters;
    header += ')';
  }
  header += ' ';
  header += instanceName;

  if (connections.empty()) {
    appendLine(out, indent, header + " ();");
    return;
  }

  appendLine(out, indent, header + " (");
  for (size_t i = 0; i < connections.size(); ++i) {
    const infer::InstanceConnection& connection = *connections[i];
    std::string line = ".";
    line += connection.portName;
    line += '(';
    line += connectionExpression(connection, ctx);
    line += ')';
    if (i + 1 != connections.size())
      line += ',';
    appendLine(out, indent + (kConnectionIndent - kModuleIndent), line);
  }
  appendLine(out, indent, ");");
}

} // namespace mhdlc::lower
