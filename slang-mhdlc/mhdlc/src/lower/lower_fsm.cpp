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
                         std::string_view nsName, const std::string& csName, int indent) {
  std::string body;
  // The state body is printed with its own begin/end; the first line is placed
  // after the case label, so the closing end must line up with the label (one
  // level under it is the block content).
  appendReindented(body, indent, textWithGotoSubstitution(*state.body, nsName));

  const std::string label =
      csName + "[_" + std::string(state.label.valueText()) + "_]";
  if (body.empty()) {
    appendLine(out, indent, label + " : ;");
    return;
  }

  const size_t newline = body.find('\n');
  const std::string firstLine =
      std::string(trimLeft(body.substr(0, newline == std::string::npos ? body.size() : newline)));
  appendLine(out, indent, label + " : " + firstLine);
  if (newline != std::string::npos)
    out += body.substr(newline + 1);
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

  // Sequential part: reset to the first declared state, then load the next
  // state register. fsm_nc omits this part entirely (the user writes it).
  if (!nonSequential) {
    const std::string clock = fsmClockName(ir, fsm, order);
    const std::string reset = fsmResetName(ir, fsm, order);
    const std::string firstState = states != 0 && fsm.states[0] &&
                                           !fsm.states[0]->label.isMissing()
                                       ? std::string(fsm.states[0]->label.valueText())
                                       : std::string();
    appendLine(out, kBodyIndent,
               "always_ff @(posedge " + clock + " or negedge " + reset + ")");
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
  appendLine(out, kBodyIndent, "always_comb begin");
  for (const auto* statement : fsm.statements) {
    if (!statement)
      continue;
    appendReindented(out, kBodyIndent * 2,
                     textWithGotoSubstitution(*statement, nsName));
  }
  appendLine(out, kBodyIndent * 2, "unique case (1'b1)");
  for (const auto* state : fsm.states) {
    if (!state || !state->body)
      continue;
    appendStateCaseItem(out, *state, nsName, csName, kBodyIndent * 3);
  }
  appendLine(out, kBodyIndent * 3,
             "default: " + nsName + " = " + std::to_string(states) + "'hX;");
  appendLine(out, kBodyIndent * 2, "endcase");
  appendLine(out, kBodyIndent, "end");
}

} // namespace mhdlc::lower
