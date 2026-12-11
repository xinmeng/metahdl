#include <catch2/catch_test_macros.hpp>

#include <string>
#include <string_view>
#include <vector>

#include "infer_test_util.hh"
#include "mhdlc/infer/infer.hh"

using namespace mhdlc;
using namespace mhdlc::infer;
using namespace mhdlc::test;

namespace {

const Diagnostic* findCode(const std::vector<Diagnostic>& diagnostics,
                           std::string_view code) {
  for (const auto& diagnostic : diagnostics) {
    if (diagnostic.code == code)
      return &diagnostic;
  }
  return nullptr;
}

bool hasCode(const std::vector<Diagnostic>& diagnostics, std::string_view code) {
  return findCode(diagnostics, code) != nullptr;
}

std::string diagnosticSummary(const std::vector<Diagnostic>& diagnostics) {
  std::string result;
  for (const auto& diagnostic : diagnostics) {
    result += diagnostic.code;
    result += "@";
    result += std::to_string(diagnostic.location.offset());
    result += " ";
  }
  return result;
}

} // namespace

TEST_CASE("fsm checks flag dead and unreachable states", "[infer][fsm]") {
  MetaHDLParser parser(
      "fsm f, clk, rst_n;\n"
      "IDLE: begin\n"
      "  if (go) goto A;\n"
      "end\n"
      "A: begin\n"
      "  goto B;\n"
      "end\n"
      "B: begin\n"
      "  goto IDLE;\n"
      "end\n"
      "LOST: begin\n"
      "  busy = 1'b0;\n"
      "end\n"
      "endfsm\n",
      "fsm_ring.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "fsm", fixture.db());
  INFO(diagnosticSummary(inferred.diagnostics));

  REQUIRE(inferred.fsms.size() == 1);
  const FsmInfo& fsm = inferred.fsms[0];
  CHECK(fsm.name == "f");
  CHECK_FALSE(fsm.nonSequential);
  CHECK(fsm.relaxed);
  REQUIRE(fsm.states.size() == 4);
  CHECK(fsm.states[0].name == "IDLE");
  CHECK(fsm.states[1].name == "A");
  CHECK(fsm.states[2].name == "B");
  CHECK(fsm.states[3].name == "LOST");

  CHECK_FALSE(fsm.states[0].unreachable);
  CHECK_FALSE(fsm.states[0].dead);
  CHECK_FALSE(fsm.states[1].unreachable);
  CHECK_FALSE(fsm.states[2].unreachable);
  CHECK(fsm.states[3].unreachable);
  CHECK(fsm.states[3].dead);

  // One-hot encoding: one bit per state.
  REQUIRE(fsm.stateWidth.constantValue());
  CHECK(*fsm.stateWidth.constantValue() == 4);
  CHECK(fsm.stateWidth.toString() == "4");

  const Diagnostic* unreachable = findCode(
      inferred.diagnostics, "mhdlc::infer.fsm-unreachable");
  REQUIRE(unreachable);
  CHECK(unreachable->severity == Severity::Warning);
  const Diagnostic* dead = findCode(inferred.diagnostics, "mhdlc::infer.fsm-dead");
  REQUIRE(dead);
  CHECK(dead->severity == Severity::Warning);
  CHECK(dead->location.valid());
}

TEST_CASE("relaxedfsm false upgrades fsm findings to errors", "[infer][fsm]") {
  MetaHDLParser parser(
      "metahdl - relaxedfsm;\n"
      "fsm f, clk, rst_n;\n"
      "IDLE: goto IDLE;\n"
      "LOST: idle_out = 1'b0;\n"
      "endfsm\n",
      "fsm_strict.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "fsm", fixture.db());
  INFO(diagnosticSummary(inferred.diagnostics));

  REQUIRE(inferred.fsms.size() == 1);
  CHECK_FALSE(inferred.fsms[0].relaxed);
  const Diagnostic* dead = findCode(inferred.diagnostics, "mhdlc::infer.fsm-dead");
  REQUIRE(dead);
  CHECK(dead->severity == Severity::Error);
  const Diagnostic* unreachable =
      findCode(inferred.diagnostics, "mhdlc::infer.fsm-unreachable");
  REQUIRE(unreachable);
  CHECK(unreachable->severity == Severity::Error);
}

TEST_CASE("unknown goto targets are errors", "[infer][fsm]") {
  MetaHDLParser parser(
      "fsm f, clk, rst_n;\n"
      "IDLE: begin\n"
      "  goto NOWHERE;\n"
      "end\n"
      "endfsm\n",
      "fsm_unknown.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "fsm", fixture.db());
  INFO(diagnosticSummary(inferred.diagnostics));

  const Diagnostic* unknown =
      findCode(inferred.diagnostics, "mhdlc::infer.fsm-unknown-goto");
  REQUIRE(unknown);
  CHECK(unknown->severity == Severity::Error);
  REQUIRE(inferred.fsms.size() == 1);
  REQUIRE(inferred.fsms[0].states.size() == 1);
  REQUIRE(inferred.fsms[0].states[0].targets.size() == 1);
  CHECK(inferred.fsms[0].states[0].targets[0] == "NOWHERE");
}

TEST_CASE("duplicate fsm state labels are errors", "[infer][fsm]") {
  MetaHDLParser parser(
      "fsm f, clk, rst_n;\n"
      "IDLE: goto IDLE;\n"
      "IDLE: goto IDLE;\n"
      "endfsm\n",
      "fsm_duplicate.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "fsm", fixture.db());
  INFO(diagnosticSummary(inferred.diagnostics));

  const Diagnostic* duplicate =
      findCode(inferred.diagnostics, "mhdlc::infer.fsm-duplicate-state");
  REQUIRE(duplicate);
  CHECK(duplicate->severity == Severity::Error);
  REQUIRE(inferred.fsms.size() == 1);
  CHECK(inferred.fsms[0].states.size() == 1);
}

TEST_CASE("fsm_nc runs the same graph checks", "[infer][fsm]") {
  MetaHDLParser parser(
      "fsm_nc f, clk, rst_n;\n"
      "IDLE: goto IDLE;\n"
      "LOST: idle_out = 1'b0;\n"
      "endfsm\n",
      "fsm_nc.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "fsm", fixture.db());
  INFO(diagnosticSummary(inferred.diagnostics));

  REQUIRE(inferred.fsms.size() == 1);
  CHECK(inferred.fsms[0].nonSequential);
  CHECK(hasCode(inferred.diagnostics, "mhdlc::infer.fsm-unreachable"));
  CHECK(hasCode(inferred.diagnostics, "mhdlc::infer.fsm-dead"));
}
