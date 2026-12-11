#include <catch2/catch_test_macros.hpp>

#include <string>
#include <string_view>
#include <vector>

#include "infer_test_util.hh"
#include "mhdlc/infer/infer.hh"
#include "mhdlc/infer/type_oracle.hh"

using namespace mhdlc;
using namespace mhdlc::infer;
using namespace mhdlc::test;

namespace {

bool hasCode(const std::vector<Diagnostic>& diagnostics, std::string_view code) {
  for (const auto& diagnostic : diagnostics) {
    if (diagnostic.code == code)
      return true;
  }
  return false;
}

} // namespace

TEST_CASE("oracle resolves widths of undeclared nets", "[infer][oracle]") {
  MetaHDLParser parser("assign o = a + b;\n", "oracle_add.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "oracle", fixture.db());

  REQUIRE(inferred.findSignal("o"));
  CHECK(inferred.findSignal("o")->width.constantValue() == 32);
  REQUIRE(inferred.findSignal("a"));
  CHECK(inferred.findSignal("a")->width.constantValue() == 32);
  REQUIRE(inferred.findSignal("b"));
  CHECK(inferred.findSignal("b")->width.constantValue() == 32);
  CHECK_FALSE(inferred.findSignal("o")->widthExplicit);

  REQUIRE(inferred.findPort("o"));
  CHECK(inferred.findPort("o")->info.dir == PortDir::Output);
  REQUIRE(inferred.findPort("a"));
  CHECK(inferred.findPort("a")->info.dir == PortDir::Input);

  CHECK(inferred.stats.usedOracle);
  CHECK(inferred.stats.oracleRounds >= 1);
  CHECK(inferred.stats.oracleRounds <= 8);
  CHECK_FALSE(inferred.stats.oracleFailed);
}

TEST_CASE("oracle widths conflict with explicit declarations", "[infer][oracle]") {
  MetaHDLParser parser("output [7:0] o;\nassign o = a + b;\n",
                       "oracle_conflict.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "oracle", fixture.db());

  REQUIRE(inferred.findSignal("o"));
  CHECK(inferred.findSignal("o")->width.constantValue() == 8);
  CHECK(inferred.findSignal("o")->widthExplicit);
  REQUIRE(inferred.findSignal("a"));
  CHECK(inferred.findSignal("a")->width.constantValue() == 32);
  CHECK(hasCode(inferred.diagnostics, "mhdlc::infer.width-conflict"));
  CHECK(inferred.stats.usedOracle);
}

TEST_CASE("parameterized widths do not need the oracle", "[infer][oracle]") {
  MetaHDLParser parser(
      "parameter W = 8;\n"
      "input [W-1:0] i;\n"
      "output [W-1:0] o;\n"
      "assign o = i;\n",
      "oracle_param.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "oracle", fixture.db());

  REQUIRE(inferred.findSignal("i"));
  CHECK(inferred.findSignal("i")->width.toString() == "W");
  REQUIRE(inferred.findSignal("o"));
  CHECK(inferred.findSignal("o")->width.toString() == "W");
  REQUIRE(inferred.findPort("i"));
  CHECK(inferred.findPort("i")->info.widthExpr == "W - 1:0");
  REQUIRE(inferred.findPort("o"));
  CHECK(inferred.findPort("o")->info.widthExpr == "W - 1:0");
  CHECK_FALSE(inferred.stats.usedOracle);
  CHECK(inferred.stats.oracleRounds == 0);
}

TEST_CASE("TypeOracle elaborates tentative declarations", "[infer][oracle]") {
  const TypeOracle oracle;

  const std::vector<TentativeDecl> tentative = {
      {"b", WidthExpr::unknown()},
      {"c", WidthExpr::constant(5)},
  };
  const OracleResult result = oracle.query("logic [7:0] a;\n", tentative);
  INFO(result.error);
  REQUIRE(result.ok);
  CHECK(result.widths.at("b") == 32);
  CHECK(result.widths.at("c") == 5);

  const OracleResult declared = TypeOracle::elaborateWidths(
      "module m;\nlogic [7:0] a;\nendmodule\n", {"a"});
  INFO(declared.error);
  REQUIRE(declared.ok);
  CHECK(declared.widths.at("a") == 8);
}

TEST_CASE("TypeOracle reports elaboration failures", "[infer][oracle]") {
  const TypeOracle oracle;
  const OracleResult result = oracle.query("this is not verilog;\n", {});
  CHECK_FALSE(result.ok);
  CHECK_FALSE(result.error.empty());
}

TEST_CASE("TypeOracle probes parameterized ranges", "[infer][oracle]") {
  const OracleResult result = TypeOracle::probeWidths(
      {{"A", "4"}, {"B", "A + 1"}},
      {{"x", "A - 1:0"}, {"y", "B - 1:0"}, {"z", ""}});
  INFO(result.error);
  REQUIRE(result.ok);
  CHECK(result.widths.at("x") == 4);
  CHECK(result.widths.at("y") == 5);
  CHECK(result.widths.at("z") == 1);
}
