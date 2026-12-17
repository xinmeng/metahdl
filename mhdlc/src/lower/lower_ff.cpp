#include <string>

#include "mhdlc/lower/lower_internal.hh"

namespace mhdlc::lower {

namespace {

/// Indentation of the `if`/`else` branches and of the items inside them,
/// relative to the block indentation.
constexpr int kBranchOffset = 3;
constexpr int kItemOffset = 6;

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
                  std::string_view trailingComment, const EmitContext& ctx) {
  std::string line = generatedExpressionText(*item.target, ctx) + " <= " +
                     generatedExpressionText(value, ctx) + ";";
  appendTrailingComment(line, trailingComment);
  appendLine(out, indent, line);
}

} // namespace

void appendFfBlock(std::string& out, const slang::syntax::MetaHDLFFStatementSyntax& ff,
                   const infer::ModuleIR& ir, size_t order, const EmitContext& ctx,
                   int indent) {
  const std::string clock = mapGeneratedName(ctx, ffClockName(ir, ff, order));
  // W3 (net_graph.cpp:380-393) resolves a missing token independently: explicit
  // token first, then `metahdl clock/reset` in effect at the block, then the
  // documented default. The always_ff must use the same names or its
  // sensitivity list disagrees with the inferred ports.
  const std::string reset = mapGeneratedName(ctx, ffResetName(ir, ff, order));

  const slang::parsing::Token headerNext =
      ff.items.empty() ? ff.endKeyword : ff.items[0]->getFirstToken();
  const std::string headerComment = sameLineTrailingComment(headerNext);

  // Keep the comment that followed `ff clk, rst_n;` on the synthesized
  // sensitivity-list line (Task 31: lowered blocks keep their comments).
  std::string headerLine =
      (ctx.verilog() ? "always @(posedge " : "always_ff @(posedge ") + clock +
      " or negedge " + reset + ")";
  appendTrailingComment(headerLine, headerComment);
  appendLine(out, indent, headerLine);

  appendLine(out, indent + kBranchOffset, "if (!" + reset + ") begin");
  for (size_t i = 0; i < ff.items.size(); ++i) {
    const auto* item = ff.items[i];
    if (!item || !item->resetValue)
      continue;
    appendLeadingComments(out, indent + kItemOffset,
                          item->getFirstToken(),
                          /* skipFirstLine */ true);
    appendFfItem(out, *item, *item->resetValue,
                 indent + kItemOffset,
                 sameLineTrailingComment(tokenAfterItem(ff, i)), ctx);
  }
  appendLine(out, indent + kBranchOffset, "end");

  appendLine(out, indent + kBranchOffset, "else begin");
  for (size_t i = 0; i < ff.items.size(); ++i) {
    const auto* item = ff.items[i];
    if (!item)
      continue;
    // Items with a reset value already emitted their leading comments in the
    // reset branch; emit them here only for the items that appear first in the
    // else branch.
    if (!item->resetValue)
      appendLeadingComments(out, indent + kItemOffset,
                            item->getFirstToken(),
                            /* skipFirstLine */ true);
    appendFfItem(out, *item, *item->expr, indent + kItemOffset,
                 sameLineTrailingComment(tokenAfterItem(ff, i)), ctx);
  }
  appendLine(out, indent + kBranchOffset, "end");
}

} // namespace mhdlc::lower
