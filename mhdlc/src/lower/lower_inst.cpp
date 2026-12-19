#include <algorithm>
#include <cctype>
#include <map>
#include <string>
#include <string_view>
#include <utility>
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
  if (!connection.expr) {
    std::string text = mapGeneratedName(ctx, connection.netName);
    if (!connection.modport.empty() && !text.empty()) {
      text += '.';
      text += connection.modport;
    }
    return text;
  }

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

bool presentToken(const slang::parsing::Token& token) {
  return !token.isMissing() && !token.rawText().empty();
}

std::string_view trimTrivia(std::string_view text) {
  size_t begin = 0;
  while (begin < text.size() &&
         (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\r' ||
          text[begin] == '\n'))
    ++begin;
  size_t end = text.size();
  while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' ||
                         text[end - 1] == '\r' || text[end - 1] == '\n'))
    --end;
  return text.substr(begin, end - begin);
}

/// Appends own-line trivia content after its first line break to @a lines.
/// Each line is trimmed of source indentation; an empty entry represents a
/// blank line. The indentation before the following token is dropped.
void collectOwnCommentLines(std::string_view raw, std::vector<std::string>& lines) {
  if (raw.empty())
    return;
  std::vector<std::string> parts;
  size_t start = 0;
  while (true) {
    const size_t end = raw.find('\n', start);
    const size_t stop = end == std::string_view::npos ? raw.size() : end;
    std::string line(raw.substr(start, stop - start));
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    size_t begin = 0;
    while (begin < line.size() && (line[begin] == ' ' || line[begin] == '\t'))
      ++begin;
    size_t finish = line.size();
    while (finish > begin &&
           (line[finish - 1] == ' ' || line[finish - 1] == '\t'))
      --finish;
    parts.emplace_back(line.substr(begin, finish - begin));
    if (end == std::string_view::npos)
      break;
    start = end + 1;
  }
  if (!parts.empty() && parts.back().empty())
    parts.pop_back();
  lines.insert(lines.end(), parts.begin(), parts.end());
}

struct LeadingTriviaParts {
  std::vector<std::string> ownLines;
  std::string trailingComment;
};

/// Splits the leading trivia of a connection-list token into a same-line
/// trailing comment (belongs to the previous source line) and own-line
/// comments/blank lines before the token.
LeadingTriviaParts splitLeadingTrivia(const slang::parsing::Token& token) {
  LeadingTriviaParts result;
  bool afterEol = false;
  bool inlineHasComment = false;
  std::string inlineRaw;
  std::string ownRaw;
  for (const auto& trivia : token.trivia()) {
    if (!afterEol) {
      if (trivia.kind == slang::parsing::TriviaKind::EndOfLine) {
        afterEol = true;
        continue;
      }
      inlineRaw += trivia.getRawText();
      if (trivia.kind == slang::parsing::TriviaKind::LineComment ||
          trivia.kind == slang::parsing::TriviaKind::BlockComment)
        inlineHasComment = true;
    }
    else {
      ownRaw += trivia.getRawText();
    }
  }
  if (inlineHasComment) {
    const std::string_view trimmed = trimTrivia(inlineRaw);
    if (!trimmed.empty()) {
      std::string comment(trimmed);
      if (comment.front() != ' ')
        comment.insert(comment.begin(), ' ');
      result.trailingComment = std::move(comment);
    }
  }
  collectOwnCommentLines(ownRaw, result.ownLines);
  return result;
}

/// Extracts comments from a token's leading trivia for placement in an inline
/// gap. Whitespace/newlines are normalized; line comments keep a line break
/// and indentation so following tokens stay outside the comment.
std::string inlineComments(const slang::parsing::Token& token, int indent) {
  std::string comments;
  for (const auto& trivia : token.trivia()) {
    if (trivia.kind != slang::parsing::TriviaKind::LineComment &&
        trivia.kind != slang::parsing::TriviaKind::BlockComment)
      continue;
    if (!comments.empty())
      comments += ' ';
    comments += trivia.getRawText();
    if (trivia.kind == slang::parsing::TriviaKind::LineComment) {
      comments += '\n';
      comments.append(static_cast<size_t>(indent), ' ');
    }
  }
  return comments;
}

struct ConnectionComments {
  std::vector<std::string> leadingLines;
  std::string afterDot;
  std::string afterPort;
  std::string insideBefore;
  std::string insideAfter;
  std::string afterClose;
  std::string trailingComment;
};

struct InstanceComments {
  std::map<std::string, ConnectionComments> byPort;
  std::vector<std::string> beforeCloseLines;
};

/// Collects comments embedded at every token boundary of the instance's
/// connection list. Connections are keyed by the port name lowering emits:
/// named/bare items use their own port name, ordered items map by position to
/// the child module's port order, and a wildcard item's comments attach to
/// the first connection it expands. That keeps comments travelling with the
/// connection when lowering sorts named ports alphabetically.
InstanceComments collectInstanceComments(
    const MetaHDLInstanceSyntax& syntax,
    const std::vector<infer::InstanceConnection>& connections,
    int connectionIndent) {
  InstanceComments result;
  std::vector<std::string> pendingLines;
  ConnectionComments* previous = nullptr;
  size_t orderedIndex = 0;
  std::string wildcardTargetPort;
  for (const auto& connection : connections) {
    if (connection.fromWildcard) {
      wildcardTargetPort = connection.portName;
      break;
    }
  }

  auto addTrailing = [&](const std::string& trailing) {
    if (trailing.empty())
      return;
    if (previous) {
      if (!previous->trailingComment.empty())
        previous->trailingComment += ' ';
      previous->trailingComment += trailing;
      return;
    }
    const std::string_view trimmed = trimTrivia(trailing);
    if (!trimmed.empty())
      pendingLines.emplace_back(trimmed);
  };

  const auto& items = syntax.items;
  for (size_t i = 0; i < items.getChildCount(); ++i) {
    const auto child = items.getChild(i);
    if (child.isToken()) {
      const slang::parsing::Token separator = child.token();
      if (previous) {
        const std::string comments = inlineComments(separator, connectionIndent);
        if (!comments.empty()) {
          if (!previous->afterClose.empty())
            previous->afterClose += ' ';
          previous->afterClose += ' ';
          previous->afterClose += comments;
        }
      }
      continue;
    }

    const auto& item = child.node()->as<MetaHDLInstanceItemSyntax>();
    if (item.kind == SyntaxKind::MetaHDLInstanceConnection) {
      const auto& named = item.as<MetaHDLInstanceConnectionSyntax>();
      const slang::parsing::Token first =
          presentToken(named.dot) ? named.dot : named.portName;
      LeadingTriviaParts leading = splitLeadingTrivia(first);
      addTrailing(leading.trailingComment);
      pendingLines.insert(pendingLines.end(), leading.ownLines.begin(),
                          leading.ownLines.end());

      ConnectionComments& comments =
          result.byPort[std::string(named.portName.valueText())];
      comments.leadingLines = std::move(pendingLines);
      pendingLines.clear();

      if (presentToken(named.dot)) {
        const std::string gap = inlineComments(named.portName, connectionIndent);
        if (!gap.empty())
          comments.afterDot = " " + gap + " ";
      }
      const bool hasOpen = presentToken(named.openParen);
      const bool hasClose = presentToken(named.closeParen);
      if (hasOpen) {
        const std::string gap = inlineComments(named.openParen, connectionIndent);
        if (!gap.empty())
          comments.afterPort = " " + gap + " ";
      }
      if (hasOpen && hasClose) {
        if (named.expr) {
          const std::string gap =
              inlineComments(named.expr->getFirstToken(), connectionIndent);
          if (!gap.empty())
            comments.insideBefore = gap + " ";
          const std::string after = inlineComments(named.closeParen, connectionIndent);
          if (!after.empty())
            comments.insideAfter = " " + after;
        }
        else {
          const std::string inside =
              inlineComments(named.closeParen, connectionIndent);
          if (!inside.empty())
            comments.insideBefore = inside;
        }
      }
      else if (hasClose) {
        const std::string after = inlineComments(named.closeParen, connectionIndent);
        if (!after.empty())
          comments.insideAfter = " " + after;
      }
      previous = &comments;
      continue;
    }

    if (item.kind == SyntaxKind::MetaHDLConnectionRule) {
      const auto& rule = item.as<MetaHDLConnectionRuleSyntax>();
      const slang::parsing::Token* fields[] = {&rule.prefix, &rule.plus,
                                               &rule.suffix, &rule.regex};
      const slang::parsing::Token* first = nullptr;
      for (const auto* field : fields) {
        if (presentToken(*field)) {
          first = field;
          break;
        }
      }
      if (first) {
        LeadingTriviaParts leading = splitLeadingTrivia(*first);
        addTrailing(leading.trailingComment);
        pendingLines.insert(pendingLines.end(), leading.ownLines.begin(),
                            leading.ownLines.end());
        for (const auto* field : fields) {
          if (!presentToken(*field) || field == first)
            continue;
          const std::string comments = inlineComments(*field, connectionIndent);
          if (!comments.empty()) {
            const std::string_view trimmed = trimTrivia(comments);
            if (!trimmed.empty())
              pendingLines.emplace_back(trimmed);
          }
        }
      }
      previous = nullptr;
    }

    if (item.kind == SyntaxKind::MetaHDLOrderedConnection) {
      const auto& ordered = item.as<MetaHDLOrderedConnectionSyntax>();
      const ExpressionSyntax* expr = ordered.expr;
      if (!expr) {
        ++orderedIndex;
        previous = nullptr;
        continue;
      }
      LeadingTriviaParts leading = splitLeadingTrivia(expr->getFirstToken());
      addTrailing(leading.trailingComment);
      pendingLines.insert(pendingLines.end(), leading.ownLines.begin(),
                          leading.ownLines.end());
      if (orderedIndex < connections.size()) {
        ConnectionComments& comments =
            result.byPort[connections[orderedIndex].portName];
        comments.leadingLines.insert(comments.leadingLines.end(),
                                     pendingLines.begin(), pendingLines.end());
        pendingLines.clear();
        previous = &comments;
      }
      else {
        previous = nullptr;
      }
      ++orderedIndex;
      continue;
    }

    if (item.kind == SyntaxKind::MetaHDLWildcardConnection) {
      const auto& wildcard = item.as<MetaHDLWildcardConnectionSyntax>();
      const slang::parsing::Token first =
          presentToken(wildcard.dot) ? wildcard.dot : wildcard.star;
      LeadingTriviaParts leading = splitLeadingTrivia(first);
      addTrailing(leading.trailingComment);
      pendingLines.insert(pendingLines.end(), leading.ownLines.begin(),
                          leading.ownLines.end());
      if (presentToken(wildcard.star)) {
        const std::string gap = inlineComments(wildcard.star, connectionIndent);
        if (!gap.empty()) {
          const std::string_view trimmed = trimTrivia(gap);
          if (!trimmed.empty())
            pendingLines.emplace_back(trimmed);
        }
      }
      if (!wildcardTargetPort.empty()) {
        ConnectionComments& comments = result.byPort[wildcardTargetPort];
        comments.leadingLines.insert(comments.leadingLines.end(),
                                     pendingLines.begin(), pendingLines.end());
        pendingLines.clear();
        previous = &comments;
      }
      else {
        previous = nullptr;
      }
      continue;
    }
  }

  LeadingTriviaParts closeLeading = splitLeadingTrivia(syntax.closeParen);
  if (!closeLeading.trailingComment.empty())
    addTrailing(closeLeading.trailingComment);
  pendingLines.insert(pendingLines.end(), closeLeading.ownLines.begin(),
                      closeLeading.ownLines.end());
  result.beforeCloseLines = std::move(pendingLines);
  return result;
}

void appendCommentLines(std::string& out, int indent,
                        const std::vector<std::string>& lines) {
  for (const auto& line : lines) {
    if (line.empty())
      out += '\n';
    else
      appendLine(out, indent, line);
  }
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
  // Preserve an explicitly declared parameterized dimension (`CNT-1:0`) so the
  // emitted declaration stays parameterized; an inferred shape has only the
  // folded range derived from the connecting interface port.
  const std::string& arrayRange = instance.declaredArrayRange.empty()
                                      ? instance.arrayRange
                                      : instance.declaredArrayRange;
  if (!arrayRange.empty()) {
    // The run holds every dimension joined by `][`, so one bracket pair wraps
    // it into the real SystemVerilog shape (`bus[0:0][3:0]()`).
    text += '[';
    text += arrayRange;
    text += ']';
  }
  text += "();";
  appendLine(out, kModuleIndent, text);
}

bool isInstanceArray(const infer::InferredInstance& instance) {
  return instance.syntax && !instance.syntax->arrayDims.empty();
}

bool instanceArrayRequiresScalarExpansion(const infer::InferredInstance& instance) {
  if (!instance.syntax)
    return false;

  // Explicit `.port(...)` items keep their source form, including an empty
  // `.port()`; every rule, dotless/bare item, ordered connection, implicit
  // named `.port`, wildcard `.*`, or port omitted from the source list needs
  // per-instance expansion and cannot be replayed as an array.
  std::vector<std::string_view> explicitPorts;
  for (const auto* item : instance.syntax->items) {
    if (!item)
      continue;
    if (item->kind != SyntaxKind::MetaHDLInstanceConnection)
      return true;
    const auto& connection = item->as<MetaHDLInstanceConnectionSyntax>();
    if (!presentToken(connection.dot) || !presentToken(connection.openParen) ||
        !presentToken(connection.closeParen))
      return true;
    explicitPorts.push_back(connection.portName.valueText());
  }
  for (const auto& connection : instance.connections) {
    const std::string_view portName(connection.portName);
    if (std::find(explicitPorts.begin(), explicitPorts.end(), portName) ==
        explicitPorts.end())
      return true;
  }
  return false;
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
  // resolved connection carries the interface instance name and any selected
  // modport, so it prints as `.port(instance)` or `.port(instance.modport)`
  // for scalar and arrayed ports alike. An array-element actual keeps its
  // complete source expression (which already carries the modport), so no
  // second suffix is appended. Verilog-2001 has no interfaces at all, so any
  // interface connection is a fatal diagnostic there (validation rejects it
  // before emission).
  //
  // Legacy mhdlc prints connections in the alphabetical order of its port map,
  // independent of the module's declaration order. Ordered connections are the
  // exception: they already carry the child module's port declaration order,
  // and the standard says the first actual binds to the first port, so keep
  // that order visible in the emitted named connections.
  std::vector<const infer::InstanceConnection*> connections;
  connections.reserve(instance.connections.size());
  bool hasOrdered = false;
  for (const auto& connection : instance.connections) {
    if (ctx.verilog() && connection.direction == mhdlc::PortDir::Interface) {
      throw LowerError(Diagnostic{
          "mhdl::verilog-unsupported",
          "interface connection '" + instance.moduleName + "." +
              connection.portName + "' cannot be represented in Verilog-2001",
          connection.location});
    }
    if (connection.kind == infer::ConnectionKind::Ordered)
      hasOrdered = true;
    connections.push_back(&connection);
  }
  if (!hasOrdered) {
    std::stable_sort(connections.begin(), connections.end(),
                     [](const infer::InstanceConnection* a,
                        const infer::InstanceConnection* b) {
                       return a->portName < b->portName;
                     });
  }

  const int connectionIndent = indent + (kConnectionIndent - kModuleIndent);
  InstanceComments comments;
  if (instance.syntax)
    comments = collectInstanceComments(*instance.syntax, instance.connections,
                                       connectionIndent);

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
    if (comments.beforeCloseLines.empty()) {
      appendLine(out, indent, header + " ();");
      return;
    }
    appendLine(out, indent, header + " (");
    appendCommentLines(out, connectionIndent, comments.beforeCloseLines);
    appendLine(out, indent, ");");
    return;
  }

  appendLine(out, indent, header + " (");
  for (size_t i = 0; i < connections.size(); ++i) {
    const infer::InstanceConnection& connection = *connections[i];
    const auto commentIt = comments.byPort.find(connection.portName);
    const ConnectionComments* connectionComments =
        commentIt == comments.byPort.end() ? nullptr : &commentIt->second;
    if (connectionComments)
      appendCommentLines(out, connectionIndent, connectionComments->leadingLines);
    std::string line = ".";
    if (connectionComments)
      line += connectionComments->afterDot;
    line += connection.portName;
    if (connectionComments)
      line += connectionComments->afterPort;
    line += '(';
    if (connectionComments)
      line += connectionComments->insideBefore;
    line += connectionExpression(connection, ctx);
    if (connectionComments)
      line += connectionComments->insideAfter;
    line += ')';
    if (connectionComments)
      line += connectionComments->afterClose;
    if (i + 1 != connections.size())
      line += ',';
    if (connectionComments)
      line += connectionComments->trailingComment;
    appendLine(out, connectionIndent, line);
  }
  appendCommentLines(out, connectionIndent, comments.beforeCloseLines);
  appendLine(out, indent, ");");
}

} // namespace mhdlc::lower
