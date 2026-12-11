#include <catch2/catch_test_macros.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "infer_test_util.hh"
#include "mhdlc/infer/infer.hh"
#include "mhdlc/infer/width.hh"

using namespace mhdlc;
using namespace mhdlc::infer;
using namespace mhdlc::test;

namespace {

constexpr std::string_view kPreamble =
    "parameter W = 8;\n"
    "parameter P = N;\n"
    "parameter [15:0] PW = 16'd5;\n"
    "typedef struct packed { logic [3:0] f; } pair_t;\n"
    "pair_t p;\n"
    "logic [7:0] v;\n"
    "logic [3:0] a;\n"
    "logic [3:0] b;\n"
    "logic [15:0] wide;\n"
    "logic scalar;\n"
    "function logic [3:0] nib(input logic [7:0] x);\n"
    "  nib = x[3:0];\n"
    "endfunction\n";

class WidthFixture {
public:
  WidthFixture() : parser_(kPreamble, "widths.mhdl"), fixture_() {
    ir_ = buildModuleIR(parser_.module(), "widths", fixture_.db());
  }

  const Scope& scope() const { return *ir_.moduleScope; }
  ModuleIR& ir() { return ir_; }

private:
  MetaHDLParser parser_;
  InferFixture fixture_;
  ModuleIR ir_;
};

bool hasCode(const std::vector<Diagnostic>& diagnostics, std::string_view code) {
  for (const auto& diagnostic : diagnostics) {
    if (diagnostic.code == code)
      return true;
  }
  return false;
}

size_t countCode(const std::vector<Diagnostic>& diagnostics, std::string_view code) {
  size_t count = 0;
  for (const auto& diagnostic : diagnostics) {
    if (diagnostic.code == code)
      ++count;
  }
  return count;
}

std::vector<const Diagnostic*> findAll(const std::vector<Diagnostic>& diagnostics,
                                       std::string_view code) {
  std::vector<const Diagnostic*> result;
  for (const auto& diagnostic : diagnostics) {
    if (diagnostic.code == code)
      result.push_back(&diagnostic);
  }
  return result;
}

} // namespace

TEST_CASE("inferWidth follows the legacy expression width table", "[infer][width]") {
  WidthFixture fixture;

  struct Case {
    std::string_view expression;
    std::optional<int64_t> bits;
    std::string_view text;
  };
  const std::vector<Case> cases = {
      // Literals: unsized decimals / unsized based literals are 32 bits.
      {"1", 32, ""},
      {"32'hdead_beef", 32, ""},
      {"8'hff", 8, ""},
      {"8'd5", 8, ""},
      {"'h5", 32, ""},
      {"1'b1", 1, ""},
      // Signal references and selects.
      {"v", 8, ""},
      {"scalar", 1, ""},
      {"v[0]", 1, ""},
      {"v[3]", 1, ""},
      {"v[3:0]", 4, ""},
      {"v[7:4]", 4, ""},
      {"v[7 -: 4]", 4, ""},
      {"v[3 +: 2]", 2, ""},
      // Concatenation and replication.
      {"{a, b}", 8, ""},
      {"{a, b, 1'b1}", 9, ""},
      {"{2{a}}", 8, ""},
      {"{W{a}}", std::nullopt, "W * 4"},
      // Arithmetic: max of the operands.
      {"a + b", 4, ""},
      {"a + 1'b1", 4, ""},
      {"a + 1", 32, ""},
      {"a - b", 4, ""},
      {"a * b", 4, ""},
      {"a / b", 4, ""},
      {"a % b", 4, ""},
      {"a ** b", 4, ""},
      {"v[3:0] + a", 4, ""},
      // Comparison and logical operators are 1 bit.
      {"a == b", 1, ""},
      {"a != b", 1, ""},
      {"a < b", 1, ""},
      {"a >= b", 1, ""},
      {"a && b", 1, ""},
      {"a || b", 1, ""},
      // Bitwise operators are max; shifts keep the left width.
      {"a & b", 4, ""},
      {"a | wide", 16, ""},
      {"a ^ b", 4, ""},
      {"a << b", 4, ""},
      {"wide >> a", 16, ""},
      // Unary.
      {"~a", 4, ""},
      {"-a", 4, ""},
      {"+a", 4, ""},
      {"!a", 1, ""},
      {"&a", 1, ""},
      {"|a", 1, ""},
      {"^a", 1, ""},
      // Ternary takes the max of the branches.
      {"a ? b : wide", 16, ""},
      {"1'b0 ? a : wide", 16, ""},
      {"(a)", 4, ""},
      // Parameters: width of the default value / declared type.
      {"W", 32, ""},
      {"PW", 16, ""},
      // Symbolic widths stay parameterized.
      {"v[P-1:0]", std::nullopt, "P"},
      {"v[P:0]", std::nullopt, "P + 1"},
      {"$clog2(P)", std::nullopt, "$clog2(P)"},
      // System and user functions.
      {"$clog2(8)", 32, ""},
      {"nib(a)", 4, ""},
      {"unknown_func(a)", std::nullopt, ""},
      {"undeclared", std::nullopt, ""},
  };

  for (const auto& testCase : cases) {
    INFO(testCase.expression);
    ExpressionParser parsed(testCase.expression);
    std::vector<Diagnostic> diagnostics;
    const WidthExpr width =
        inferWidth(parsed.expression(), fixture.scope(), diagnostics);
    if (testCase.bits) {
      REQUIRE(width.constantValue().has_value());
      CHECK(*width.constantValue() == *testCase.bits);
    }
    else {
      CHECK_FALSE(width.constantValue().has_value());
    }
    if (!testCase.text.empty())
      CHECK(width.toString() == testCase.text);
  }
}

TEST_CASE("inferWidth reports M2 diagnostics for casts and aggregates",
          "[infer][width][m2]") {
  WidthFixture fixture;

  {
    ExpressionParser parsed("8'(a)");
    std::vector<Diagnostic> diagnostics;
    const WidthExpr width = inferWidth(parsed.expression(), fixture.scope(), diagnostics);
    CHECK(width.isUnknown());
    CHECK(hasCode(diagnostics, "mhdl::infer.m2-unsupported"));
  }
  {
    ExpressionParser parsed("p.f");
    std::vector<Diagnostic> diagnostics;
    const WidthExpr width = inferWidth(parsed.expression(), fixture.scope(), diagnostics);
    CHECK(width.isUnknown());
    CHECK(hasCode(diagnostics, "mhdl::infer.m2-unsupported"));
  }
}

TEST_CASE("module inference fills Phase A widths and ranges", "[infer][width][module]") {
  MetaHDLParser parser(
      "parameter W = 8;\n"
      "parameter P = N;\n"
      "input [7:0] i;\n"
      "input [W-1:0] d;\n"
      "input [P-1:0] e;\n"
      "output [7 -: 4] o;\n"
      "output [3 +: 2] q;\n"
      "assign o2 = i;\n",
      "widths_module.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "widths", fixture.db());

  REQUIRE(inferred.findPort("i"));
  CHECK(inferred.findPort("i")->info.widthExpr == "7:0");
  REQUIRE(inferred.findPort("d"));
  CHECK(inferred.findPort("d")->info.widthExpr == "W - 1:0");
  REQUIRE(inferred.findPort("e"));
  CHECK(inferred.findPort("e")->info.widthExpr == "P - 1:0");
  REQUIRE(inferred.findPort("o"));
  CHECK(inferred.findPort("o")->info.widthExpr == "3:0");
  REQUIRE(inferred.findPort("q"));
  CHECK(inferred.findPort("q")->info.widthExpr == "1:0");

  REQUIRE(inferred.findSignal("i"));
  CHECK(inferred.findSignal("i")->width.constantValue() == 8);
  CHECK(inferred.findSignal("i")->widthExplicit);
  REQUIRE(inferred.findSignal("d"));
  CHECK(inferred.findSignal("d")->width.toString() == "W");
  CHECK(inferred.findSignal("d")->widthExplicit);
  REQUIRE(inferred.findSignal("o2"));
  CHECK(inferred.findSignal("o2")->width.constantValue() == 8);
  CHECK_FALSE(inferred.findSignal("o2")->widthExplicit);
}

TEST_CASE("multi-dimensional arrays report M2 instead of narrowing",
          "[infer][width][m2]") {
  MetaHDLParser parser(
      "logic [3:0][7:0] mda;\n"
      "logic [7:0] mem [0:3];\n"
      "assign o = mda[0];\n"
      "assign q = mem[0];\n",
      "widths_mda.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "mda", fixture.db());

  // Packed MDA and unpacked/declarator dimensions are outside M1: report M2
  // and keep the width unresolved instead of silently using one dimension.
  CHECK(countCode(inferred.diagnostics, "mhdl::infer.m2-unsupported") >= 2);

  REQUIRE(inferred.findSignal("mda"));
  CHECK(inferred.findSignal("mda")->width.constantValue() != 4);
  REQUIRE(inferred.findSignal("mem"));
  CHECK(inferred.findSignal("mem")->width.constantValue() != 8);
}

TEST_CASE("symbolic width joins are canonical and converge", "[infer][width]") {
  const WidthExpr p = WidthExpr::symbol("P");
  const WidthExpr q = WidthExpr::symbol("Q");
  const WidthExpr pq = WidthExpr::max(p, q);

  // Join is idempotent and independent of argument order.
  CHECK(WidthExpr::max(pq, p) == pq);
  CHECK(WidthExpr::max(pq, q) == pq);
  CHECK(WidthExpr::max(pq, pq) == pq);
  CHECK(WidthExpr::max(q, p) == pq);
  CHECK(pq.containsMax());
  // A max join has no SystemVerilog range syntax.
  CHECK(widthRangeText(pq).empty());
}

TEST_CASE("symbolic width joins do not churn or reach port text",
          "[infer][width]") {
  MetaHDLParser parser(
      "parameter P = 8;\n"
      "parameter Q = 9;\n"
      "input [P-1:0] i1;\n"
      "input [Q-1:0] i2;\n"
      "assign o = i1;\n"
      "assign o = i2;\n",
      "widths_join.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "joins", fixture.db());

  REQUIRE(inferred.findSignal("o"));
  CHECK(inferred.findSignal("o")->width.toString() == "max(P, Q)");
  // One widening round plus one verification round; a nested-max join would
  // keep changing for all 16 rounds.
  CHECK(inferred.stats.phaseARounds <= 2);
  CHECK(inferred.stats.oracleRounds == 0);
  CHECK(hasCode(inferred.diagnostics, "mhdl::infer.unresolved-width"));
  REQUIRE(inferred.findPort("o"));
  CHECK(inferred.findPort("o")->info.widthExpr.find("max(") == std::string::npos);
  CHECK(inferred.findPort("o")->info.widthExpr.empty());
}

TEST_CASE("assignment width mismatches are warnings", "[infer][width]") {
  MetaHDLParser parser(
      "output [7:0] o;\n"
      "output [7:0] p;\n"
      "assign o = 0;\n"
      "assign p = p + 1;\n",
      "widths_warn.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "warns", fixture.db());

  REQUIRE(inferred.findSignal("o"));
  CHECK(inferred.findSignal("o")->width.constantValue() == 8);
  REQUIRE(inferred.findSignal("p"));
  CHECK(inferred.findSignal("p")->width.constantValue() == 8);

  const std::vector<const Diagnostic*> conflicts =
      findAll(inferred.diagnostics, "mhdl::infer.width-conflict");
  REQUIRE(conflicts.size() == 2);
  for (const Diagnostic* conflict : conflicts)
    CHECK(conflict->severity == Severity::Warning);
  CHECK_FALSE(hasErrors(inferred.diagnostics));
}

TEST_CASE("declared packed ranges keep their bounds and true width",
          "[infer][width][range]") {
  MetaHDLParser parser(
      "input [15:8] a;\n"
      "output [0:7] y;\n"
      "logic [15:8] w;\n"
      "assign w = a;\n"
      "assign y = w;\n",
      "widths_ranges.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "ranges", fixture.db());

  // A byte lane keeps its declared indexing: the width is 8, not -6, and the
  // port text is the declared range, not (width-1):0.
  REQUIRE(inferred.findSignal("a"));
  CHECK(inferred.findSignal("a")->width.constantValue() == 8);
  CHECK(inferred.findSignal("a")->widthExplicit);
  REQUIRE(inferred.findPort("a"));
  CHECK(inferred.findPort("a")->info.widthExpr == "15:8");

  // Ascending constant ranges are eight-bit vectors too.
  REQUIRE(inferred.findSignal("y"));
  CHECK(inferred.findSignal("y")->width.constantValue() == 8);
  REQUIRE(inferred.findPort("y"));
  CHECK(inferred.findPort("y")->info.widthExpr == "0:7");

  // Internal declarations carry the declared text for the emitter.
  REQUIRE(inferred.findSignal("w"));
  CHECK(inferred.findSignal("w")->width.constantValue() == 8);
  CHECK(inferred.findSignal("w")->declaredRangeText == "15:8");
  CHECK_FALSE(hasCode(inferred.diagnostics, "mhdl::infer.range-orientation"));
}

TEST_CASE("symbolic non-descending ranges warn once and preserve text",
          "[infer][width][range]") {
  MetaHDLParser parser(
      "parameter W = 8;\n"
      "input [0:W-1] a;\n"
      "output o;\n"
      "assign o = a[0];\n",
      "widths_ascending.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "ascending", fixture.db());

  REQUIRE(inferred.findPort("a"));
  CHECK(inferred.findPort("a")->info.widthExpr == "0:W - 1");
  CHECK(countCode(inferred.diagnostics, "mhdl::infer.range-orientation") == 1);
  CHECK_FALSE(hasErrors(inferred.diagnostics));
}

TEST_CASE("initialized declarations stay internal and keep their width",
          "[infer][width][init]") {
  MetaHDLParser parser(
      "const logic [3:0] K = 4'd3;\n"
      "input [7:0] a;\n"
      "output [3:0] o;\n"
      "assign o = a ? K : 4'd0;\n",
      "widths_init.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "init", fixture.db());

  REQUIRE(inferred.findSignal("K"));
  CHECK(inferred.findSignal("K")->direction == PortDir::NonPort);
  CHECK(inferred.findSignal("K")->hasInitializer);
  CHECK(inferred.findSignal("K")->width.constantValue() == 4);
  CHECK(inferred.findPort("K") == nullptr);
  CHECK(inferred.findPort("a"));
  CHECK(inferred.findPort("o"));
}

TEST_CASE("unsupported declaration types are inference errors",
          "[infer][width][failclosed]") {
  MetaHDLParser parser(
      "input logic [3:0][7:0] bus;\n"
      "output o;\n"
      "assign o = bus[0][0];\n",
      "widths_mda_error.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "mda_error", fixture.db());

  const std::vector<const Diagnostic*> errors =
      findAll(inferred.diagnostics, "mhdl::infer.unsupported-decl-width");
  REQUIRE(errors.size() == 1);
  CHECK(errors[0]->severity == Severity::Error);
  CHECK(errors[0]->message.find("bus") != std::string::npos);
  CHECK(hasErrors(inferred.diagnostics));
}

TEST_CASE("package-scoped widths warn but keep the declared range",
          "[infer][width][package]") {
  MetaHDLParser parser(
      "package pkg;\n"
      "  localparam W = 8;\n"
      "endpackage\n"
      "import pkg::*;\n"
      "input [W-1:0] a;\n"
      "output o;\n"
      "assign o = a[0];\n",
      "widths_package.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "pkgwidth", fixture.db());

  REQUIRE(inferred.findPort("a"));
  CHECK(inferred.findPort("a")->info.widthExpr == "W - 1:0");
  const std::vector<const Diagnostic*> warnings =
      findAll(inferred.diagnostics, "mhdl::infer.unresolved-decl-width");
  REQUIRE(warnings.size() == 1);
  CHECK(warnings[0]->severity == Severity::Warning);
  CHECK(warnings[0]->message.find("'a'") != std::string::npos);
  CHECK_FALSE(hasErrors(inferred.diagnostics));
}
