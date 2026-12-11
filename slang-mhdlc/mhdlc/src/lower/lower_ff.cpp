#include <string>

#include "mhdlc/lower/lower_internal.hh"

namespace mhdlc::lower {

void appendFfBlock(std::string& out, const slang::syntax::MetaHDLFFStatementSyntax& ff,
                   const infer::ModuleIR& ir, size_t order) {
  const std::string clock = ffClockName(ir, ff, order);
  // W3 (net_graph.cpp:380-393) resolves a missing token independently: explicit
  // token first, then `metahdl clock/reset` in effect at the block, then the
  // documented default. The always_ff must use the same names or its
  // sensitivity list disagrees with the inferred ports.
  const std::string reset = ffResetName(ir, ff, order);

  appendLine(out, 3,
             "always_ff @(posedge " + clock + " or negedge " + reset + ")");
  appendLine(out, 6, "if (!" + reset + ") begin");
  for (const auto* item : ff.items) {
    if (!item || !item->resetValue)
      continue;
    appendLine(out, 9, expressionText(*item->target) + " <= " +
                           expressionText(*item->resetValue) + ";");
  }
  appendLine(out, 6, "end");
  appendLine(out, 6, "else begin");
  for (const auto* item : ff.items) {
    if (!item)
      continue;
    appendLine(out, 9, expressionText(*item->target) + " <= " +
                           expressionText(*item->expr) + ";");
  }
  appendLine(out, 6, "end");
}

} // namespace mhdlc::lower
