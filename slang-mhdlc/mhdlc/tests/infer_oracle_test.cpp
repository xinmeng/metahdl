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

const Diagnostic* findCode(const std::vector<Diagnostic>& diagnostics,
                           std::string_view code) {
  for (const auto& diagnostic : diagnostics) {
    if (diagnostic.code == code)
      return &diagnostic;
  }
  return nullptr;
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
  const Diagnostic* conflict =
      findCode(inferred.diagnostics, "mhdl::infer.width-conflict");
  REQUIRE(conflict);
  // An ordinary assignment is context-determined: the legacy compiler warns
  // instead of failing on the mismatch.
  CHECK(conflict->severity == Severity::Warning);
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
  // Unknown tentative widths use the legacy 1-bit default, not 32 bits.
  CHECK(result.widths.at("b") == 1);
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

TEST_CASE("TypeOracle reads widths back from elaborated expressions",
          "[infer][oracle]") {
  const TypeOracle oracle;

  // Unsized arithmetic hit the mhdlc integer default (mandated by Task 24).
  const OracleResult arithmetic = oracle.query(
      "assign o = a + b;\n",
      {{"a", WidthExpr::unknown()},
       {"b", WidthExpr::unknown()},
       {"o", WidthExpr::unknown()}});
  INFO(arithmetic.error);
  REQUIRE(arithmetic.ok);
  CHECK(arithmetic.widths.at("a") == 32);
  CHECK(arithmetic.widths.at("b") == 32);
  CHECK(arithmetic.widths.at("o") == 32);
  CHECK(arithmetic.expressionEvidence >= 1);

  // Bitwise operators keep the legacy max-of-operands width, which is the
  // 1-bit default when both operands are unresolved.
  const OracleResult bitwise = oracle.query(
      "assign o = a & b;\n",
      {{"a", WidthExpr::unknown()},
       {"b", WidthExpr::unknown()},
       {"o", WidthExpr::unknown()}});
  INFO(bitwise.error);
  REQUIRE(bitwise.ok);
  CHECK(bitwise.widths.at("a") == 1);
  CHECK(bitwise.widths.at("b") == 1);
  CHECK(bitwise.widths.at("o") == 1);

  // A declared width context-widens unresolved operands.
  const OracleResult widened = oracle.query(
      "logic [7:0] i;\nassign o = i + 1'b0;\n",
      {{"o", WidthExpr::unknown()}});
  INFO(widened.error);
  REQUIRE(widened.ok);
  CHECK(widened.widths.at("o") == 8);

  // No expression evidence means the 1-bit default survives.
  const OracleResult sink = oracle.query("", {{"clk", WidthExpr::unknown()}});
  INFO(sink.error);
  REQUIRE(sink.ok);
  CHECK(sink.widths.at("clk") == 1);
}

TEST_CASE("unconstrained signals keep the legacy one-bit width",
          "[infer][oracle]") {
  MetaHDLParser parser(
      "ff clk, rst_n;\n"
      "  q_ff, d;\n"
      "  r_ff, d, 1'b0;\n"
      "endff\n",
      "oracle_ff_widths.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "ff_widths", fixture.db());

  for (const std::string_view name : {"clk", "rst_n", "q_ff", "d", "r_ff"}) {
    INFO(name);
    REQUIRE(inferred.findSignal(name));
    // Clocks/resets/ff data carry no width evidence beyond the scalar default.
    CHECK(inferred.findSignal(name)->width.constantValue() == 1);
    CHECK_FALSE(inferred.findSignal(name)->widthExplicit);
  }
}

TEST_CASE("procedural expressions widen data but not sensitivity signals",
          "[infer][oracle]") {
  MetaHDLParser parser(
      "input [7:0] d;\n"
      "always_ff @(posedge clk) begin\n"
      "  q <= d;\n"
      "end\n",
      "oracle_always_ff.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "always_ff_widths", fixture.db());

  REQUIRE(inferred.findSignal("q"));
  CHECK(inferred.findSignal("q")->width.constantValue() == 8);
  REQUIRE(inferred.findSignal("clk"));
  CHECK(inferred.findSignal("clk")->width.constantValue() == 1);
}
