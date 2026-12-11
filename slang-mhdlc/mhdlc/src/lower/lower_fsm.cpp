#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include "mhdlc/lower/lower_internal.hh"

namespace mhdlc::lower {

namespace {

constexpr int kBodyIndent = 3;

std::string_view trimLeft(std::string_view text) {
  size_t begin = 0;
  while (begin < text.size() &&
         (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\r' ||
          text[begin] == '\n'))
    ++begin;
  return text.substr(begin);
}

/// Width text of an N-state one-hot encoding: `N-1:0`.
std::string stateRange(size_t states) {
  return std::to_string(states - 1) + ":0";
}

/// One-hot encoding of state @a index: bit @a index set in an N-bit vector.
std::string oneHotBits(size_t states, size_t index) {
  std::string bits(states, '0');
  bits[states - 1 - index] = '1';
  return bits;
}

/// The token whose leading trivia carries the same-line comment after state
/// @a index (the next state label, or `endfsm` for the last state).
slang::parsing::Token tokenAfterState(const slang::syntax::MetaHDLFSMStatementSyntax& fsm,
                                      size_t index) {
  if (index + 1 < fsm.states.size())
    return fsm.states[index + 1]->label;
  return fsm.endKeyword;
}

/// Removes the first trivia line of a prologue statement: everything up to and
/// including the first EndOfLine trivia carried by @a firstToken. Used for the
/// prologue statements: their first trivia line is the remainder of the
/// previous source line (the fsm header or the previous statement), whose
/// same-line comment was already emitted on a synthesized line. Cutting at the
/// trivia boundary leaves a multi-line block comment intact and never eats the
/// first physical line of a statement that spans several lines.
std::string stripFirstTriviaLine(const slang::parsing::Token& firstToken,
                                 std::string_view text) {
  size_t prefix = 0;
  for (const auto& trivia : firstToken.trivia()) {
    prefix += trivia.getRawText().size();
    if (trivia.kind == slang::parsing::TriviaKind::EndOfLine)
      return std::string(text.substr(std::min(prefix, text.size())));
  }
  return std::string(text);
}

/// Prints a `goto T;` statement as `<nsName> = T;`, keeping the goto keyword's
/// leading trivia so the replacement stays on its original line.
void appendGotoReplacement(const slang::syntax::MetaHDLGotoStatementSyntax& go,
                           std::string_view nsName, std::string& out) {
  for (const auto& trivia : go.keyword.trivia())
    out += trivia.getRawText();
  out += nsName;
  out += " = ";
  out += go.target.valueText();
  out += ";";
}

/// Prints @a node preserving its original layout, replacing every `goto T;`
/// with `<nsName> = T;` (Task 29: goto -> next-state assignment).
void appendWithGotoSubstitution(const slang::syntax::SyntaxNode& node,
                                std::string_view nsName, std::string& out) {
  using namespace slang::syntax;
  for (uint32_t i = 0; i < node.getChildCount(); ++i) {
    if (const SyntaxNode* child = node.childNode(i)) {
      if (child->kind == SyntaxKind::MetaHDLGotoStatement) {
        appendGotoReplacement(child->as<MetaHDLGotoStatementSyntax>(), nsName, out);
        continue;
      }
      appendWithGotoSubstitution(*child, nsName, out);
      continue;
    }
    const slang::parsing::Token token = node.childToken(i);
    for (const auto& trivia : token.trivia())
      out += trivia.getRawText();
    if (!token.isMissing())
      out += token.rawText();
  }
}

std::string textWithGotoSubstitution(const slang::syntax::SyntaxNode& node,
                                     std::string_view nsName) {
  std::string out;
  // A state body can be a bare goto statement rather than a begin/end block.
  if (node.kind == slang::syntax::SyntaxKind::MetaHDLGotoStatement) {
    appendGotoReplacement(node.as<slang::syntax::MetaHDLGotoStatementSyntax>(), nsName,
                          out);
    return out;
  }
  appendWithGotoSubstitution(node, nsName, out);
  return out;
}

void appendStateCaseItem(std::string& out, const slang::syntax::MetaHDLFSMStateSyntax& state,
                         std::string_view nsName, const std::string& csName, int indent,
                         std::string_view trailingComment) {
  std::string body;
  // The state body is printed with its own begin/end; the first line is placed
  // after the case label, so the closing end must line up with the label (one
  // level under it is the block content).
  appendReindented(body, indent, textWithGotoSubstitution(*state.body, nsName));

  const std::string label =
      csName + "[_" + std::string(state.label.valueText()) + "_]";
  if (body.empty()) {
    std::string line = label + " : ;";
    appendTrailingComment(line, trailingComment);
    appendLine(out, indent, line);
    return;
  }

  const size_t newline = body.find('\n');
  const std::string firstLine =
      std::string(trimLeft(body.substr(0, newline == std::string::npos ? body.size() : newline)));
  appendLine(out, indent, label + " : " + firstLine);
  if (newline != std::string::npos)
    out += body.substr(newline + 1);
  // Attach the comment that followed the state's last source line (`end`, a
  // bare `goto`, ...) to the last synthesized line.
  appendTrailingComment(out, trailingComment);
}

} // namespace

void collectFsmDeclarations(const slang::syntax::MetaHDLFSMStatementSyntax& fsm,
                            std::vector<DeclEntry>& out) {
  const size_t states = fsm.states.size();
  if (states == 0)
    return;
  const std::string range = stateRange(states);
  std::string name(fsm.name.valueText());

  for (size_t i = 0; i < states; ++i) {
    const auto* state = fsm.states[i];
    if (!state || state->label.isMissing())
      continue;
    const std::string stateName(state->label.valueText());
    out.push_back(DeclEntry{
        stateName, "const logic [" + range + "] " + stateName + " = " +
                       std::to_string(states) + "'b" + oneHotBits(states, i) + ";"});
    out.push_back(DeclEntry{"_" + stateName + "_",
                            "const int _" + stateName + "_ = " + std::to_string(i) + ";"});
  }

  out.push_back(DeclEntry{name + "_cs",
                          "logic [" + range + "] " + name + "_cs;"});
  out.push_back(DeclEntry{name + "_ns",
                          "logic [" + range + "] " + name + "_ns;"});
}

void appendFsmBlock(std::string& out, const slang::syntax::MetaHDLFSMStatementSyntax& fsm,
                    const infer::ModuleIR& ir, size_t order) {
  const size_t states = fsm.states.size();
  if (states == 0)
    return;

  const std::string name(fsm.name.valueText());
  const std::string csName = name + "_cs";
  const std::string nsName = name + "_ns";
  const bool nonSequential =
      fsm.kind == slang::syntax::SyntaxKind::MetaHDLFSMNCStatement;

  // Same-line comment after the `fsm ...;` header. Its token is the next
  // prologue statement, the first state label, or `endfsm`.
  const slang::parsing::Token headerNext =
      !fsm.statements.empty() ? fsm.statements[0]->getFirstToken()
      : !fsm.states.empty() ? fsm.states[0]->label
                            : fsm.endKeyword;
  const std::string headerComment = sameLineTrailingComment(headerNext);

  // Sequential part: reset to the first declared state, then load the next
  // state register. fsm_nc omits this part entirely (the user writes it).
  if (!nonSequential) {
    const std::string clock = fsmClockName(ir, fsm, order);
    const std::string reset = fsmResetName(ir, fsm, order);
    const std::string firstState =
        fsm.states[0] && !fsm.states[0]->label.isMissing()
            ? std::string(fsm.states[0]->label.valueText())
            : std::string();
    std::string headerLine =
        "always_ff @(posedge " + clock + " or negedge " + reset + ")";
    appendTrailingComment(headerLine, headerComment);
    appendLine(out, kBodyIndent, headerLine);
    appendLine(out, kBodyIndent * 2, "if (!" + reset + ") begin");
    if (!firstState.empty())
      appendLine(out, kBodyIndent * 3, csName + " <= " + firstState + ";");
    appendLine(out, kBodyIndent * 2, "end");
    appendLine(out, kBodyIndent * 2, "else begin");
    appendLine(out, kBodyIndent * 3, csName + " <= " + nsName + ";");
    appendLine(out, kBodyIndent * 2, "end");
    appendBlankLine(out);
  }

  // Combinational part: prologue statements, then a unique case over the
  // one-hot current-state register.
  std::string combHeader = "always_comb begin";
  if (nonSequential)
    appendTrailingComment(combHeader, headerComment);
  appendLine(out, kBodyIndent, combHeader);

  bool firstStatement = true;
  for (size_t i = 0; i < fsm.statements.size(); ++i) {
    const auto* statement = fsm.statements[i];
    if (!statement)
      continue;
    std::string text = textWithGotoSubstitution(*statement, nsName);
    // The first line of a statement's text is the remainder of the previous
    // source line: for the first statement that is the fsm header's same-line
    // comment (emitted on the always_comb/always_ff line), and for every later
    // statement it is the trailing comment attached to the previous statement's
    // synthesized line. Drop it so neither comment is duplicated. Genuine
    // leading comments of the statement start on the next line and survive.
    if (!firstStatement || !headerComment.empty())
      text = stripFirstTriviaLine(statement->getFirstToken(), text);
    firstStatement = false;

    std::string rendered;
    appendReindented(rendered, kBodyIndent * 2, text);
    // Preserve the comment that followed this prologue statement's last line.
    const slang::parsing::Token next =
        i + 1 < fsm.statements.size() ? fsm.statements[i + 1]->getFirstToken()
        : !fsm.states.empty()          ? fsm.states[0]->label
                                       : fsm.endKeyword;
    appendTrailingComment(rendered, sameLineTrailingComment(next));
    out += rendered;
  }

  appendLine(out, kBodyIndent * 2, "unique case (1'b1)");
  for (size_t i = 0; i < fsm.states.size(); ++i) {
    const auto* state = fsm.states[i];
    if (!state || !state->body)
      continue;
    // Comments above the state label. The first trivia line is the previous
    // header/state's same-line comment, which is emitted as a trailing comment.
    appendLeadingComments(out, kBodyIndent * 3, state->label,
                          /* skipFirstLine */ true);
    appendStateCaseItem(out, *state, nsName, csName, kBodyIndent * 3,
                        sameLineTrailingComment(tokenAfterState(fsm, i)));
  }
  appendLine(out, kBodyIndent * 3,
             "default: " + nsName + " = " + std::to_string(states) + "'hX;");
  appendLine(out, kBodyIndent * 2, "endcase");
  appendLine(out, kBodyIndent, "end");
}

} // namespace mhdlc::lower
