#include <catch2/catch_test_macros.hpp>

#include <stdexcept>
#include <string>

#include "infer_test_util.hh"
#include "lower_test_util.hh"
#include "mhdlc/lower/lower.hh"

namespace {

using namespace mhdlc;

/// Parses, infers and lowers one module. The parser owns the CST the inferred
/// module points into, so everything happens inside this helper.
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

TEST_CASE("module skeleton emits sorted header ports and declarations",
          "[lower][skeleton]") {
  const std::string sv = lowerText(
      "input i1;\n"
      "input i2;\n"
      "output o;\n"
      "assign o = i1 & i2;\n",
      "basic");

  const std::string expected =
      "module basic (\n"
      "   i1,\n"
      "   i2,\n"
      "   o\n"
      ");\n"
      "\n"
      "   input logic i1;\n"
      "   input logic i2;\n"
      "   output logic o;\n"
      "\n"
      // Unmodified members keep their CST layout (Task 31: original trivia,
      // no re-indentation).
      "assign o = i1 & i2;\n"
      "\n"
      "endmodule\n";
  CHECK(sv == expected);
  INFO(test::elaborationError(sv));
  CHECK(test::elaborationError(sv).empty());
}

TEST_CASE("header and declarations are both global alphabetical",
          "[lower][skeleton]") {
  const std::string sv = lowerText(
      "input z_in;\n"
      "inout io;\n"
      "output a_out;\n"
      "assign a_out = z_in;\n"
      "assign io = z_in ? 1'b1 : 1'bz;\n",
      "grouping");

  const std::string expected =
      "module grouping (\n"
      "   a_out,\n"
      "   io,\n"
      "   z_in\n"
      ");\n"
      "\n"
      "   output logic a_out;\n"
      "   inout wire io;\n"
      "   input logic z_in;\n"
      "\n"
      // Two consecutive source lines stay consecutive and keep their original
      // column (no synthesized blank line or indentation).
      "assign a_out = z_in;\n"
      "assign io = z_in ? 1'b1 : 1'bz;\n"
      "\n"
      "endmodule\n";
  CHECK(sv == expected);
  INFO(test::elaborationError(sv));
  CHECK(test::elaborationError(sv).empty());
}

TEST_CASE("declared internal nets become logic declarations", "[lower][skeleton]") {
  const std::string sv = lowerText(
      "input b;\n"
      "input a;\n"
      "output z;\n"
      "output [3:0] y;\n"
      "logic [7:0] tmp;\n"
      "assign tmp = {6'b0, a, b};\n"
      "assign z = tmp[0];\n"
      "assign y = tmp[3:0];\n"
      "metahdl + relaxedfsm;\n",
      "internal");

  // The header and the declaration section are the same global alphabetical
  // list, so both put a, b, y, z in name order.
  CHECK(sv.find("module internal (\n   a,\n   b,\n   y,\n   z\n);") != std::string::npos);
  CHECK(sv.find("   input logic a;\n   input logic b;\n   output logic [3:0] y;\n"
                "   output logic z;") != std::string::npos);
  // Internal declarations are sorted by name.
  CHECK(sv.find("   logic [7:0] tmp;") != std::string::npos);
  // `metahdl` control statements are consumed, never emitted.
  CHECK(sv.find("metahdl") == std::string::npos);
  // Ports are not redeclared as logic (a duplicate variable declaration would
  // not elaborate).
  CHECK(sv.find("\n   logic [3:0] y;") == std::string::npos);
  INFO(test::elaborationError(sv));
  CHECK(test::elaborationError(sv).empty());
}

TEST_CASE("forceWidthOutput attaches a range to every signal", "[lower][skeleton]") {
  Options options;
  options.forceWidthOutput = true;
  const std::string sv = lowerText(
      "input i;\n"
      "output o;\n"
      "logic tmp;\n"
      "assign tmp = i;\n"
      "assign o = tmp;\n",
      "forced", options);

  CHECK(sv.find("input logic [0:0] i;") != std::string::npos);
  CHECK(sv.find("output logic [0:0] o;") != std::string::npos);
  CHECK(sv.find("logic [0:0] tmp;") != std::string::npos);
  INFO(test::elaborationError(sv));
  CHECK(test::elaborationError(sv).empty());
}

TEST_CASE("parameters are emitted before declarations", "[lower][skeleton]") {
  const std::string sv = lowerText(
      "parameter W = 8;\n"
      "localparam D = 4;\n"
      "input [W-1:0] i;\n"
      "output [W-1:0] o;\n"
      "assign o = i;\n",
      "params");

  CHECK(sv.find("   parameter W = 8;\n   localparam D = 4;\n") != std::string::npos);
  CHECK(sv.find("input logic [W - 1:0] i;") != std::string::npos);
  CHECK(sv.find("output logic [W - 1:0] o;") != std::string::npos);
  INFO(test::elaborationError(sv));
  CHECK(test::elaborationError(sv).empty());
}

TEST_CASE("unmodified body members and rawcode pass through", "[lower][skeleton]") {
  const std::string sv = lowerText(
      "input i;\n"
      "output logic o;\n"
      "rawcode\n"
      "// kept verbatim\n"
      "endrawcode\n"
      "always_comb begin\n"
      "  o = i;\n"
      "end\n",
      "body");

  // rawcode contents are emitted without the rawcode/endrawcode delimiters.
  CHECK(sv.find("// kept verbatim") != std::string::npos);
  CHECK(sv.find("rawcode") == std::string::npos);
  CHECK(sv.find("endrawcode") == std::string::npos);
  // Unmodified procedural members are printed from the CST: original column
  // and the original two-space body indentation survive (Task 31).
  CHECK(sv.find("always_comb begin\n  o = i;\nend") != std::string::npos);
  CHECK(sv.find("   always_comb begin") == std::string::npos);
  INFO(test::elaborationError(sv));
  CHECK(test::elaborationError(sv).empty());
}

TEST_CASE("lowerToVerilog emits Verilog-2001 for the same inferred module",
          "[lower][skeleton]") {
  test::MetaHDLParser parser("input i;\noutput o;\nassign o = i;\n", "verilog.mhdl");
  test::InferFixture fixture;
  auto& module = parser.module();
  auto inferred = infer::inferModule(module, "verilog", fixture.db());
  INFO(test::diagnosticSummary(inferred.diagnostics));
  REQUIRE(test::unexpectedDiagnostics(inferred.diagnostics).empty());
  const std::string verilog = lower::lowerToVerilog(module, inferred, Options{});
  CHECK(verilog.find("   input wire i;") != std::string::npos);
  CHECK(verilog.find("   output wire o;") != std::string::npos);
  CHECK(verilog.find("logic") == std::string::npos);
  CHECK(test::elaborationError(verilog, "verilog.v").empty());
}

TEST_CASE("declared packed ranges survive SystemVerilog lowering",
          "[lower][skeleton][range]") {
  const std::string sv = lowerText(
      "input [15:8] a;\n"
      "output [0:7] y;\n"
      "logic [15:8] w;\n"
      "assign w = a;\n"
      "assign y = w;\n",
      "ranges");

  CHECK(sv.find("   input logic [15:8] a;") != std::string::npos);
  CHECK(sv.find("   output logic [0:7] y;") != std::string::npos);
  CHECK(sv.find("   logic [15:8] w;") != std::string::npos);
  CHECK(sv.find("[7:0] a") == std::string::npos);
  INFO(test::elaborationError(sv));
  CHECK(test::elaborationError(sv).empty());
}

TEST_CASE("initialized declarations are printed verbatim and never ports",
          "[lower][skeleton][init]") {
  const std::string sv = lowerText(
      "const logic [3:0] K = 4'd3;\n"
      "input [7:0] a;\n"
      "output [3:0] o;\n"
      "assign o = a ? K : 4'd0;\n",
      "initconst");

  CHECK(sv.find("const logic [3:0] K = 4'd3;") != std::string::npos);
  CHECK(sv.find("input logic [3:0] K;") == std::string::npos);
  CHECK(sv.find("module initconst (\n   a,\n   o\n);") != std::string::npos);
  INFO(test::elaborationError(sv));
  CHECK(test::elaborationError(sv).empty());
}
