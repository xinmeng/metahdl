#include <string>

#include "mhdlc/lower/lower_internal.hh"

namespace mhdlc::lower {

namespace {

constexpr int kBodyIndent = 3;
constexpr int kBranchIndent = 6;
constexpr int kItemIndent = 9;

/// The token whose leading trivia carries the same-line comment after item
/// @a index (the next item, or `endff` for the last item).
slang::parsing::Token tokenAfterItem(
    const slang::syntax::MetaHDLFFStatementSyntax& ff, size_t index) {
  if (index + 1 < ff.items.size())
    return ff.items[index + 1]->getFirstToken();
  return ff.endKeyword;
}

/// Appends one synthesized `target <= value;` line with the item's same-line
/// trailing comment. Leading comments are emitted by the caller, only for the
/// first branch in which the item appears, so they are never duplicated.
void appendFfItem(std::string& out,
                  const slang::syntax::MetaHDLFFItemSyntax& item,
                  const slang::syntax::ExpressionSyntax& value, int indent,
                  std::string_view trailingComment) {
  std::string line =
      expressionText(*item.target) + " <= " + expressionText(value) + ";";
  appendTrailingComment(line, trailingComment);
  appendLine(out, indent, line);
}

} // namespace

void appendFfBlock(std::string& out, const slang::syntax::MetaHDLFFStatementSyntax& ff,
                   const infer::ModuleIR& ir, size_t order, const EmitContext& ctx) {
  const std::string clock = ffClockName(ir, ff, order);
  // W3 (net_graph.cpp:380-393) resolves a missing token independently: explicit
  // token first, then `metahdl clock/reset` in effect at the block, then the
  // documented default. The always_ff must use the same names or its
  // sensitivity list disagrees with the inferred ports.
  const std::string reset = ffResetName(ir, ff, order);

  const slang::parsing::Token headerNext =
      ff.items.empty() ? ff.endKeyword : ff.items[0]->getFirstToken();
  const std::string headerComment = sameLineTrailingComment(headerNext);

  // Keep the comment that followed `ff clk, rst_n;` on the synthesized
  // sensitivity-list line (Task 31: lowered blocks keep their comments).
  std::string headerLine =
      (ctx.verilog() ? "always @(posedge " : "always_ff @(posedge ") + clock +
      " or negedge " + reset + ")";
  appendTrailingComment(headerLine, headerComment);
  appendLine(out, kBodyIndent, headerLine);

  appendLine(out, kBranchIndent, "if (!" + reset + ") begin");
  for (size_t i = 0; i < ff.items.size(); ++i) {
    const auto* item = ff.items[i];
    if (!item || !item->resetValue)
      continue;
    appendLeadingComments(out, kItemIndent, item->getFirstToken(),
                          /* skipFirstLine */ true);
    appendFfItem(out, *item, *item->resetValue, kItemIndent,
                 sameLineTrailingComment(tokenAfterItem(ff, i)));
  }
  appendLine(out, kBranchIndent, "end");

  appendLine(out, kBranchIndent, "else begin");
  for (size_t i = 0; i < ff.items.size(); ++i) {
    const auto* item = ff.items[i];
    if (!item)
      continue;
    // Items with a reset value already emitted their leading comments in the
    // reset branch; emit them here only for the items that appear first in the
    // else branch.
    if (!item->resetValue)
      appendLeadingComments(out, kItemIndent, item->getFirstToken(),
                            /* skipFirstLine */ true);
    appendFfItem(out, *item, *item->expr, kItemIndent,
                 sameLineTrailingComment(tokenAfterItem(ff, i)));
  }
  appendLine(out, kBranchIndent, "end");
}

} // namespace mhdlc::lower
