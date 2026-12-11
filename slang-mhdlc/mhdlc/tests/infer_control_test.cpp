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

size_t countCode(const std::vector<Diagnostic>& diagnostics, std::string_view code) {
  size_t count = 0;
  for (const auto& diagnostic : diagnostics) {
    if (diagnostic.code == code)
      ++count;
  }
  return count;
}

const Diagnostic* findMention(const std::vector<Diagnostic>& diagnostics,
                              std::string_view code, std::string_view needle) {
  for (const auto& diagnostic : diagnostics) {
    if (diagnostic.code == code &&
        diagnostic.message.find(needle) != std::string::npos)
      return &diagnostic;
  }
  return nullptr;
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

TEST_CASE("bare control statements keep earlier assignments and warn",
          "[infer][control]") {
  MetaHDLParser parser(
      "metahdl + portchk;\n"
      "metahdl portchk;\n"
      "output y;\n",
      "control_bare_portchk.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "bare_portchk", fixture.db());
  INFO(diagnosticSummary(inferred.diagnostics));

  // `metahdl portchk;` is a no-op: the earlier `+ portchk` stays effective.
  CHECK(inferred.portCheck);
  CHECK(hasCode(inferred.diagnostics, "mhdl::infer.portchk"));

  const Diagnostic* noop =
      findCode(inferred.diagnostics, "mhdl::infer.control-noop");
  REQUIRE(noop);
  CHECK(noop->severity == Severity::Warning);
  CHECK(noop->message.find("nothing is done for 'portchk'") != std::string::npos);
  CHECK(noop->location.valid());
}

TEST_CASE("bare portchk alone leaves port checking at its default",
          "[infer][control]") {
  MetaHDLParser parser(
      "metahdl portchk;\n"
      "output y;\n",
      "control_bare_portchk_alone.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "bare_alone", fixture.db());
  INFO(diagnosticSummary(inferred.diagnostics));

  CHECK_FALSE(inferred.portCheck);
  CHECK_FALSE(hasCode(inferred.diagnostics, "mhdl::infer.portchk"));
  CHECK(countCode(inferred.diagnostics, "mhdl::infer.control-noop") == 1);
}

TEST_CASE("equals assignments still set boolean controls", "[infer][control]") {
  MetaHDLParser enabled(
      "metahdl portchk = 1;\n"
      "output y;\n",
      "control_equals_on.mhdl");
  auto& enabledUnit = enabled.module();
  INFO(enabled.diagnosticSummary());
  REQUIRE_FALSE(enabled.hasErrors());
  InferFixture enabledFixture;
  InferredModule enabledModule =
      inferModule(enabledUnit, "equals_on", enabledFixture.db());
  CHECK(enabledModule.portCheck);
  CHECK(hasCode(enabledModule.diagnostics, "mhdl::infer.portchk"));

  MetaHDLParser disabled(
      "metahdl + portchk;\n"
      "metahdl portchk = false;\n"
      "output y;\n",
      "control_equals_off.mhdl");
  auto& disabledUnit = disabled.module();
  INFO(disabled.diagnosticSummary());
  REQUIRE_FALSE(disabled.hasErrors());
  InferFixture disabledFixture;
  InferredModule disabledModule =
      inferModule(disabledUnit, "equals_off", disabledFixture.db());
  CHECK_FALSE(disabledModule.portCheck);
  CHECK_FALSE(hasCode(disabledModule.diagnostics, "mhdl::infer.portchk"));
}

TEST_CASE("bare clock and reset controls keep earlier names",
          "[infer][control]") {
  MetaHDLParser parser(
      "metahdl clock = clk_a;\n"
      "metahdl reset = rst_a;\n"
      "metahdl clock;\n"
      "metahdl reset;\n"
      "ff;\n"
      "  q, d;\n"
      "endff\n",
      "control_bare_clock.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "bare_clock", fixture.db());
  INFO(diagnosticSummary(inferred.diagnostics));

  REQUIRE(inferred.findSignal("clk_a"));
  REQUIRE(inferred.findSignal("rst_a"));
  CHECK(inferred.findSignal("clock") == nullptr);
  CHECK(inferred.findSignal("reset_n") == nullptr);
  CHECK(countCode(inferred.diagnostics, "mhdl::infer.control-noop") == 2);
}

TEST_CASE("relaxedfsm applies from its source position per FSM",
          "[infer][control][fsm]") {
  MetaHDLParser parser(
      "fsm defaulted;\n"
      "IDLE: goto IDLE;\n"
      "LOST: lost_d = 1'b0;\n"
      "endfsm\n"
      "metahdl - relaxedfsm;\n"
      "fsm strict;\n"
      "IDLE: goto IDLE;\n"
      "LOST: lost_s = 1'b0;\n"
      "endfsm\n"
      "metahdl + relaxedfsm;\n"
      "fsm relaxed;\n"
      "IDLE: goto IDLE;\n"
      "LOST: lost_r = 1'b0;\n"
      "endfsm\n",
      "control_relaxedfsm.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "relaxedfsm", fixture.db());
  INFO(diagnosticSummary(inferred.diagnostics));

  REQUIRE(inferred.fsms.size() == 3);
  // Unset keeps the documented default (relaxed).
  CHECK(inferred.fsms[0].name == "defaulted");
  CHECK(inferred.fsms[0].relaxed);
  CHECK_FALSE(inferred.fsms[1].relaxed);
  CHECK(inferred.fsms[2].relaxed);

  const Diagnostic* defaulted =
      findMention(inferred.diagnostics, "mhdl::infer.fsm-dead", "FSM 'defaulted'");
  REQUIRE(defaulted);
  CHECK(defaulted->severity == Severity::Warning);
  const Diagnostic* strict =
      findMention(inferred.diagnostics, "mhdl::infer.fsm-dead", "FSM 'strict'");
  REQUIRE(strict);
  CHECK(strict->severity == Severity::Error);
  const Diagnostic* relaxed =
      findMention(inferred.diagnostics, "mhdl::infer.fsm-dead", "FSM 'relaxed'");
  REQUIRE(relaxed);
  CHECK(relaxed->severity == Severity::Warning);
}

TEST_CASE("bare relaxedfsm does not change the effective value",
          "[infer][control][fsm]") {
  MetaHDLParser parser(
      "metahdl - relaxedfsm;\n"
      "metahdl relaxedfsm;\n"
      "fsm f;\n"
      "IDLE: goto IDLE;\n"
      "LOST: lost = 1'b0;\n"
      "endfsm\n",
      "control_bare_relaxedfsm.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "bare_relaxedfsm", fixture.db());
  INFO(diagnosticSummary(inferred.diagnostics));

  REQUIRE(inferred.fsms.size() == 1);
  CHECK_FALSE(inferred.fsms[0].relaxed);
  const Diagnostic* dead = findCode(inferred.diagnostics, "mhdl::infer.fsm-dead");
  REQUIRE(dead);
  CHECK(dead->severity == Severity::Error);
  CHECK(countCode(inferred.diagnostics, "mhdl::infer.control-noop") == 1);
}
