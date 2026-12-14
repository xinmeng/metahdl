#include "mhdlc/infer/fsm_check.hh"

#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "slang/syntax/AllSyntax.h"

namespace mhdlc::infer {
namespace {

using namespace slang::syntax;

void collectGotos(const SyntaxNode& node,
                  std::vector<const MetaHDLGotoStatementSyntax*>& gotos) {
  if (node.kind == SyntaxKind::MetaHDLGotoStatement) {
    gotos.push_back(&node.as<MetaHDLGotoStatementSyntax>());
    return;
  }
  for (uint32_t i = 0; i < node.getChildCount(); i++) {
    if (const SyntaxNode* child = node.childNode(i))
      collectGotos(*child, gotos);
  }
}

} // namespace

std::vector<FsmInfo> checkFsms(const ModuleIR& ir,
                               std::vector<Diagnostic>& diagnostics) {
  std::vector<FsmInfo> result;
  for (const auto& block : ir.blocks) {
    if (block.kind != BlockIR::Kind::FSM || !block.syntax)
      continue;
    const auto& fsm = block.syntax->as<MetaHDLFSMStatementSyntax>();

    // `relaxedfsm` is an EVAR: controls apply from their source position
    // onward, so resolve it as of this block and default to relaxed.
    const bool relaxed =
        ir.boolControlAt("relaxedfsm", block.order, /*resetValue=*/true).value_or(true);

    FsmInfo info;
    info.name = std::string(fsm.name.valueText());
    info.location = fsm.keyword.location();
    info.nonSequential = block.syntax->kind == SyntaxKind::MetaHDLFSMNCStatement;
    info.relaxed = relaxed;

    std::set<std::string> names;
    std::vector<const MetaHDLFSMStateSyntax*> stateSyntax;
    for (auto* state : fsm.states) {
      if (!state || state->label.isMissing() || state->label.valueText().empty())
        continue;
      FsmStateInfo stateInfo;
      stateInfo.name = std::string(state->label.valueText());
      stateInfo.location = state->label.location();
      if (!names.insert(stateInfo.name).second) {
        diagnostics.push_back(Diagnostic::error(
            "mhdl::infer.fsm-duplicate-state",
            "FSM '" + info.name + "' has duplicate state '" + stateInfo.name + "'",
            stateInfo.location));
        continue;
      }
      info.states.push_back(std::move(stateInfo));
      stateSyntax.push_back(state);
    }

    // Collect goto targets and validate them against the state set.
    std::map<std::string, std::vector<std::string>> edges;
    for (size_t i = 0; i < stateSyntax.size(); ++i) {
      std::vector<const MetaHDLGotoStatementSyntax*> gotos;
      collectGotos(*stateSyntax[i]->body, gotos);
      for (const auto* gotoStatement : gotos) {
        const std::string target(gotoStatement->target.valueText());
        info.states[i].targets.push_back(target);
        if (!names.contains(target)) {
          diagnostics.push_back(Diagnostic::error(
              "mhdl::infer.fsm-unknown-goto",
              "FSM '" + info.name + "' state '" + info.states[i].name +
                  "' jumps to unknown state '" + target + "'",
              gotoStatement->target.location()));
          continue;
        }
        edges[info.states[i].name].push_back(target);
      }
    }

    // Reachability from the initial (reset) state.
    std::set<std::string> reachable;
    if (!info.states.empty()) {
      std::vector<std::string> pending{info.states.front().name};
      reachable.insert(info.states.front().name);
      while (!pending.empty()) {
        const std::string current = std::move(pending.back());
        pending.pop_back();
        auto it = edges.find(current);
        if (it == edges.end())
          continue;
        for (const auto& target : it->second) {
          if (reachable.insert(target).second)
            pending.push_back(target);
        }
      }
    }

    const Severity severity = relaxed ? Severity::Warning : Severity::Error;
    for (auto& state : info.states) {
      state.dead = state.targets.empty();
      state.unreachable = !reachable.contains(state.name);
      if (state.dead) {
        diagnostics.push_back(Diagnostic(
            severity, "mhdl::infer.fsm-dead",
            "FSM '" + info.name + "' state '" + state.name +
                "' has no outgoing transition",
            state.location));
      }
      if (state.unreachable) {
        diagnostics.push_back(Diagnostic(
            severity, "mhdl::infer.fsm-unreachable",
            "FSM '" + info.name + "' state '" + state.name +
                "' is unreachable from the initial state",
            state.location));
      }
    }

    info.stateWidth = info.states.empty()
                          ? WidthExpr::unknown()
                          : WidthExpr::constant(
                                static_cast<int64_t>(info.states.size()));
    result.push_back(std::move(info));
  }
  return result;
}

} // namespace mhdlc::infer
