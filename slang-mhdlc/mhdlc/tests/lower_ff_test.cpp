#include <catch2/catch_test_macros.hpp>

#include <cctype>
#include <string>
#include <string_view>

#include "infer_test_util.hh"
#include "lower_test_util.hh"
#include "mhdlc/lower/lower.hh"

namespace {

using namespace mhdlc;

/// Golden comparisons for ff/fsm output normalize whitespace and indentation
/// only (the plan allows this for the manual examples); token order and every
/// token itself are compared exactly.
std::string normalize(std::string_view text) {
  std::string out;
  bool pendingSpace = false;
  for (char c : text) {
    if (std::isspace(static_cast<unsigned char>(c))) {
      pendingSpace = !out.empty();
      continue;
    }
    if (pendingSpace) {
      out += ' ';
      pendingSpace = false;
    }
    out += c;
  }
  return out;
}

std::string lowerText(std::string_view text, std::string_view name,
                      Options options = {}) {
  test::MetaHDLParser parser(text, std::string(name) + ".mhdl");
  test::InferFixture fixture;
  auto& module = parser.module();
  REQUIRE_FALSE(parser.hasErrors());
  auto inferred = infer::inferModule(module, std::string(name), fixture.db());
  // Lowering assumes inference reported no errors; a fatal diagnostic would
  // otherwise flow into the generated text silently. Only W3's expected
  // unused-output lint warnings (unloaded top-level outputs) are tolerated.
  INFO(test::diagnosticSummary(inferred.diagnostics));
  REQUIRE(test::unexpectedDiagnostics(inferred.diagnostics).empty());
  // Goldens predate `line directives; -L keeps them byte-identical.
  options.noLineDirective = true;
  return lower::lowerToSystemVerilog(module, inferred, options);
}

} // namespace

TEST_CASE("ff-endff lowers like the manual example", "[lower][ff]") {
  const std::string sv = lowerText(
      "input a;\n"
      "input b;\n"
      "input clk_a;\n"
      "input clk_a_rst_n;\n"
      "output logic a_ff;\n"
      "output logic b_ff;\n"
      "output logic c_ff;\n"
      "ff clk_a, clk_a_rst_n;\n"
      "  a_ff, a, 1'b0;\n"
      "  b_ff, b;\n"
      "  c_ff, a_ff & b_ff, 1'b0;\n"
      "endff\n",
      "ffsample");

  const std::string expected = R"(
module ffsample (
   a,
   a_ff,
   b,
   b_ff,
   c_ff,
   clk_a,
   clk_a_rst_n
);

   input logic a;
   output logic a_ff;
   input logic b;
   output logic b_ff;
   output logic c_ff;
   input logic clk_a;
   input logic clk_a_rst_n;

   always_ff @(posedge clk_a or negedge clk_a_rst_n)
      if (!clk_a_rst_n) begin
         a_ff <= 1'b0;
         c_ff <= 1'b0;
      end
      else begin
         a_ff <= a;
         b_ff <= b;
         c_ff <= a_ff & b_ff;
      end

endmodule
)";
  CHECK(normalize(sv) == normalize(expected));
  INFO(test::elaborationError(sv));
  CHECK(test::elaborationError(sv).empty());
}

TEST_CASE("bare ff uses the default clock and reset", "[lower][ff]") {
  const std::string sv = lowerText(
      "input d;\n"
      "output logic q;\n"
      "ff;\n"
      "  q, d;\n"
      "endff\n",
      "ffdefault");

  CHECK(sv.find("input logic clock;") != std::string::npos);
  CHECK(sv.find("input logic reset_n;") != std::string::npos);
  // No reset value: the reset branch exists (so the sensitivity list agrees
  // with the inferred clock/reset ports) but is empty; the line only appears in
  // the else branch.
  CHECK(normalize(sv).find(normalize(R"(
always_ff @(posedge clock or negedge reset_n)
   if (!reset_n) begin
   end
   else begin
      q <= d;
   end
)")) != std::string::npos);
  INFO(test::elaborationError(sv));
  CHECK(test::elaborationError(sv).empty());
}

TEST_CASE("ff clock and reset follow metahdl controls by source position",
          "[lower][ff]") {
  const std::string sv = lowerText(
      "metahdl clock = clk_a;\n"
      "metahdl reset = rst_a;\n"
      "input clk_a;\n"
      "input rst_a;\n"
      "input d;\n"
      "output logic q1;\n"
      "ff;\n"
      "  q1, d;\n"
      "endff\n"
      "metahdl clock = clk_b;\n"
      "metahdl reset = rst_b;\n"
      "input clk_b;\n"
      "input rst_b;\n"
      "output logic q2;\n"
      "ff;\n"
      "  q2, d;\n"
      "endff\n",
      "ffcontrol");

  const std::string normalized = normalize(sv);
  CHECK(normalized.find("always_ff @(posedge clk_a or negedge rst_a)") !=
        std::string::npos);
  CHECK(normalized.find("always_ff @(posedge clk_b or negedge rst_b)") !=
        std::string::npos);
  CHECK(sv.find("metahdl") == std::string::npos);
  INFO(test::elaborationError(sv));
  CHECK(test::elaborationError(sv).empty());
}

TEST_CASE("ff with an explicit clock still uses the effective reset", "[lower][ff]") {
  const std::string sv = lowerText(
      "input clk_a;\n"
      "input d;\n"
      "output logic q;\n"
      "ff clk_a;\n"
      "  q, d;\n"
      "endff\n",
      "ffclockonly");

  const std::string normalized = normalize(sv);
  // W3 loads the effective reset for a missing token; the always_ff must agree
  // with the inferred reset port (legacy emitted a clock-only block here).
  CHECK(normalized.find("always_ff @(posedge clk_a or negedge reset_n)") !=
        std::string::npos);
  CHECK(sv.find("input logic reset_n;") != std::string::npos);
  INFO(test::elaborationError(sv));
  CHECK(test::elaborationError(sv).empty());
}
