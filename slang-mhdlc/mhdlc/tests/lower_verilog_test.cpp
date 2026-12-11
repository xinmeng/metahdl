#include <catch2/catch_test_macros.hpp>

#include <cctype>
#include <fstream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>

#include "infer_test_util.hh"
#include "lower_test_util.hh"
#include "mhdlc/lower/lower.hh"

namespace {

using namespace mhdlc;

/// Golden comparisons normalize whitespace and indentation only; token order
/// and every token itself are compared exactly.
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

std::string fixtureSource(std::string_view name) {
  std::ifstream file(std::string(MHDLC_FIXTURE_DIR) + "/infer/" + std::string(name));
  if (!file)
    throw std::runtime_error("cannot open fixture " + std::string(name));
  std::stringstream buffer;
  buffer << file.rdbuf();
  return buffer.str();
}

/// Parses, infers and lowers to Verilog-2001. The parser owns the CST the
/// inferred module points into, so everything happens inside this helper.
std::string lowerText(std::string_view text, std::string_view name,
                      Options options = {}) {
  test::MetaHDLParser parser(text, std::string(name) + ".mhdl");
  test::InferFixture fixture;
  auto& module = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());
  auto inferred = infer::inferModule(module, std::string(name), fixture.db());
  INFO(test::diagnosticSummary(inferred.diagnostics));
  REQUIRE(test::unexpectedDiagnostics(inferred.diagnostics).empty());
  // Goldens predate `line directives; -L keeps them byte-identical.
  options.noLineDirective = true;
  return lower::lowerToVerilog(module, inferred, options);
}

/// Elaborates generated Verilog-2001 text (a `.v` buffer, so slang uses the
/// legacy-friendly parse path; `always @*` and `wire`/`reg` are legal there).
std::string verilogElaborationError(std::string_view text,
                                    std::string_view dependency = {}) {
  std::string full(dependency);
  if (!full.empty())
    full += "\n";
  full += text;
  return test::elaborationError(full, "lowered.v");
}

/// Lowers a fixture that Verilog-2001 must reject. The returned diagnostic
/// proves that `lowerToVerilog` threw, i.e. that no output text was produced.
std::optional<lower::Diagnostic> verilogUnsupported(std::string_view text,
                                                    std::string_view name) {
  test::MetaHDLParser parser(text, std::string(name) + ".mhdl");
  test::InferFixture fixture;
  auto& module = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());
  auto inferred = infer::inferModule(module, std::string(name), fixture.db());
  INFO(test::diagnosticSummary(inferred.diagnostics));
  REQUIRE(test::unexpectedDiagnostics(inferred.diagnostics).empty());
  try {
    (void)lower::lowerToVerilog(module, inferred, Options{});
  }
  catch (const lower::LowerError& error) {
    return error.diagnostic();
  }
  return std::nullopt;
}

/// Asserts that @a source is rejected with `mhdl::verilog-unsupported` at the
/// first occurrence of @a offendingText.
void checkVerilogUnsupported(std::string_view source, std::string_view name,
                             std::string_view offendingText,
                             std::string_view messagePart = {}) {
  INFO(std::string(source));
  const auto diagnostic = verilogUnsupported(source, name);
  REQUIRE(diagnostic.has_value());
  CHECK(diagnostic->code == "mhdl::verilog-unsupported");
  CHECK(diagnostic->location.offset() == source.find(offendingText));
  if (!messagePart.empty())
    CHECK(diagnostic->message.find(messagePart) != std::string::npos);
}

} // namespace

TEST_CASE("verilog skeleton uses non-ANSI ports and wire/reg declarations",
          "[lower][verilog]") {
  const std::string v = lowerText(
      "input i1;\n"
      "input i2;\n"
      "output o;\n"
      "logic tmp;\n"
      "assign tmp = i1;\n"
      "assign o = tmp & i2;\n",
      "veriskeleton");

  const std::string expected =
      "module veriskeleton (\n"
      "   i1,\n"
      "   i2,\n"
      "   o\n"
      ");\n"
      "\n"
      "   input wire i1;\n"
      "   input wire i2;\n"
      "   output wire o;\n"
      "\n"
      "   wire tmp;\n"
      "\n"
      "assign tmp = i1;\n"
      "assign o = tmp & i2;\n"
      "\n"
      "endmodule\n";
  CHECK(v == expected);
  INFO(verilogElaborationError(v));
  CHECK(verilogElaborationError(v).empty());
}

TEST_CASE("procedural outputs become reg and always_comb becomes always @*",
          "[lower][verilog]") {
  const std::string v = lowerText(
      "input i;\n"
      "output o;\n"
      "always_comb begin\n"
      "  o = i;\n"
      "end\n",
      "verilogcomb");

  CHECK(v.find("   output reg o;") != std::string::npos);
  CHECK(v.find("   input wire i;") != std::string::npos);
  CHECK(v.find("always @* begin") != std::string::npos);
  CHECK(v.find("always_comb") == std::string::npos);
  INFO(verilogElaborationError(v));
  CHECK(verilogElaborationError(v).empty());
}

TEST_CASE("user-written always_ff and named-block locals are translated",
          "[lower][verilog]") {
  const std::string v = lowerText(
      "input clk;\n"
      "input [1:0] d;\n"
      "output logic [1:0] q;\n"
      "output logic [1:0] tmp_out;\n"
      "always_ff @(posedge clk) begin\n"
      "  q <= d;\n"
      "end\n"
      "always_comb begin : comb_blk\n"
      "  logic [1:0] lcl;\n"
      "  lcl = d;\n"
      "  tmp_out = lcl;\n"
      "end\n",
      "veriloguser");

  CHECK(v.find("   output reg [1:0] q;") != std::string::npos);
  CHECK(v.find("always @(posedge clk) begin") != std::string::npos);
  CHECK(v.find("always_ff") == std::string::npos);
  CHECK(v.find("always_comb") == std::string::npos);
  CHECK(v.find("always @* begin : comb_blk") != std::string::npos);
  // A local procedural variable must be a reg in Verilog-2001.
  CHECK(v.find("  reg [1:0] lcl;") != std::string::npos);
  INFO(verilogElaborationError(v));
  CHECK(verilogElaborationError(v).empty());
}

TEST_CASE("always_latch becomes a level-sensitive always block", "[lower][verilog]") {
  const std::string v = lowerText(
      "input en;\n"
      "input d;\n"
      "output logic q;\n"
      "always_latch begin\n"
      "  if (en) q = d;\n"
      "end\n",
      "veriloglatch");

  CHECK(v.find("   output reg q;") != std::string::npos);
  CHECK(v.find("always @* begin") != std::string::npos);
  CHECK(v.find("always_latch") == std::string::npos);
  INFO(v);
  INFO(verilogElaborationError(v));
  CHECK(verilogElaborationError(v).empty());
}

TEST_CASE("a logic function return type drops its keyword in verilog mode",
          "[lower][verilog]") {
  const std::string v = lowerText(
      "input [7:0] i;\n"
      "output [7:0] o;\n"
      "function logic [7:0] inc;\n"
      "  input logic [7:0] x;\n"
      "  inc = x + 1'b1;\n"
      "endfunction\n"
      "assign o = inc(i);\n",
      "verilogfunc");

  INFO(v);
  CHECK(normalize(v).find(normalize("function [7:0] inc;")) != std::string::npos);
  CHECK(v.find("function logic") == std::string::npos);
  // A non-ANSI function port is a variable already; its `logic` keyword must
  // not become `reg` (illegal in a function port declaration).
  CHECK(normalize(v).find(normalize("input [7:0] x;")) != std::string::npos);
  CHECK(v.find("input reg") == std::string::npos);
  INFO(verilogElaborationError(v));
  CHECK(verilogElaborationError(v).empty());
}

TEST_CASE("verilog signed vectors keep their signing", "[lower][verilog]") {
  const std::string v = lowerText(
      "input logic signed [7:0] i;\n"
      "output logic signed [7:0] o;\n"
      "assign o = i;\n",
      "verilogsigned");

  CHECK(v.find("   input wire signed [7:0] i;") != std::string::npos);
  CHECK(v.find("   output wire signed [7:0] o;") != std::string::npos);
  INFO(verilogElaborationError(v));
  CHECK(verilogElaborationError(v).empty());
}

TEST_CASE("ff lowers to a plain always block with reg outputs", "[lower][verilog]") {
  const std::string v = lowerText(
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
      "verilogff");

  const std::string expected = R"(
module verilogff (
   a,
   a_ff,
   b,
   b_ff,
   c_ff,
   clk_a,
   clk_a_rst_n
);

   input wire a;
   output reg a_ff;
   input wire b;
   output reg b_ff;
   output reg c_ff;
   input wire clk_a;
   input wire clk_a_rst_n;

   always @(posedge clk_a or negedge clk_a_rst_n)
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
  CHECK(normalize(v) == normalize(expected));
  INFO(verilogElaborationError(v));
  CHECK(verilogElaborationError(v).empty());
}

TEST_CASE("fsm lowers to localparams and always blocks", "[lower][verilog]") {
  const std::string v = lowerText(
      "input clk;\n"
      "input rst_n;\n"
      "input req;\n"
      "output ack;\n"
      "fsm cmdrx, clk, rst_n;\n"
      "ack = 1'b0;\n"
      "IDLE: begin\n"
      "   if ( req ) goto DATA;\n"
      "   else goto IDLE;\n"
      "end\n"
      "DATA: begin\n"
      "   ack = 1'b1;\n"
      "   goto IDLE;\n"
      "end\n"
      "endfsm\n",
      "verilogfsm");

  const std::string normalized = normalize(v);
  // Verilog-2001 constant forms: vector localparam per state, integer
  // localparam for the index, reg for the state registers.
  CHECK(normalized.find(normalize(
      "localparam [1:0] DATA = 2'b10; localparam [1:0] IDLE = 2'b01; "
      "localparam integer _DATA_ = 1; localparam integer _IDLE_ = 0; "
      "reg [1:0] cmdrx_cs; reg [1:0] cmdrx_ns;")) != std::string::npos);
  CHECK(normalized.find(normalize(
      "always @(posedge clk or negedge rst_n) if (!rst_n) begin "
      "cmdrx_cs <= IDLE; end else begin cmdrx_cs <= cmdrx_ns; end")) !=
        std::string::npos);
  CHECK(normalized.find(normalize(
      "always @* begin ack = 1'b0; unique case (1'b1)")) != std::string::npos);
  CHECK(v.find("always_comb") == std::string::npos);
  CHECK(v.find("always_ff") == std::string::npos);
  CHECK(v.find("const logic") == std::string::npos);
  INFO(verilogElaborationError(v));
  CHECK(verilogElaborationError(v).empty());
}

TEST_CASE("case modifiers honor the three -verilog policies", "[lower][verilog]") {
  const std::string source =
      "input [1:0] sel;\n"
      "output logic o;\n"
      "always_comb begin\n"
      "  unique case (sel)\n"
      "    2'd0: o = 1'b0;\n"
      "    default: o = 1'b1;\n"
      "  endcase\n"
      "end\n";

  Options propagate;
  const std::string propagated = lowerText(source, "casemodp", propagate);
  INFO(propagated);
  CHECK(propagated.find("unique case (sel)") != std::string::npos);
  CHECK(propagated.find("`NO_UNIQUE") == std::string::npos);

  Options macro;
  macro.caseModifier = CaseModifier::Macro;
  const std::string macroText = lowerText(source, "casemodm", macro);
  INFO(macroText);
  // Legacy CStmtCASE::Print form, including the checked-in "sysnthesis" typo.
  CHECK(macroText.find("`ifdef USE_UNIQUE\n"
                       "  unique case ( sel )\n"
                       "`else\n"
                       "  case ( sel ) // sysnthesis parallel_case\n"
                       "`endif\n") != std::string::npos);
  CHECK(macroText.find("`NO_UNIQUE") == std::string::npos);
  // With USE_UNIQUE undefined the `else branch is plain Verilog-2001.
  INFO(verilogElaborationError(macroText));
  CHECK(verilogElaborationError(macroText).empty());

  Options eliminate;
  eliminate.caseModifier = CaseModifier::Eliminate;
  const std::string eliminated = lowerText(source, "casemode", eliminate);
  CHECK(eliminated.find("unique") == std::string::npos);
  CHECK(eliminated.find("   case (sel)") != std::string::npos);
  INFO(verilogElaborationError(eliminated));
  CHECK(verilogElaborationError(eliminated).empty());
}

TEST_CASE("priority case modifiers follow the same policy", "[lower][verilog]") {
  const std::string source =
      "input [1:0] sel;\n"
      "output logic o;\n"
      "always_comb begin\n"
      "  priority case (sel)\n"
      "    2'd0: o = 1'b0;\n"
      "    default: o = 1'b1;\n"
      "  endcase\n"
      "end\n";

  const std::string propagated = lowerText(source, "priop");
  CHECK(propagated.find("priority case (sel)") != std::string::npos);

  Options macro;
  macro.caseModifier = CaseModifier::Macro;
  const std::string macroText = lowerText(source, "priom", macro);
  INFO(macroText);
  CHECK(macroText.find("`ifdef USE_UNIQUE\n"
                       "  priority case ( sel )\n"
                       "`else\n"
                       "  case ( sel ) // sysnthesis parallel_case\n"
                       "`endif\n") != std::string::npos);
  CHECK(macroText.find("`NO_UNIQUE") == std::string::npos);
  INFO(verilogElaborationError(macroText));
  CHECK(verilogElaborationError(macroText).empty());

  Options eliminate;
  eliminate.caseModifier = CaseModifier::Eliminate;
  const std::string eliminated = lowerText(source, "prioe", eliminate);
  INFO(eliminated);
  CHECK(eliminated.find("priority") == std::string::npos);
  CHECK(eliminated.find("   case (sel)") != std::string::npos);
  INFO(verilogElaborationError(eliminated));
  CHECK(verilogElaborationError(eliminated).empty());
}

TEST_CASE("fsm case modifier obeys the policy", "[lower][verilog]") {
  const std::string source =
      "input clk;\n"
      "input rst_n;\n"
      "input req;\n"
      "output ack;\n"
      "fsm f, clk, rst_n;\n"
      "ack = 1'b0;\n"
      "IDLE: begin\n"
      "   if ( req ) goto IDLE;\n"
      "end\n"
      "endfsm\n";

  Options macro;
  macro.caseModifier = CaseModifier::Macro;
  const std::string macroText = lowerText(source, "fsmcasemodm", macro);
  INFO(macroText);
  CHECK(macroText.find("`ifdef USE_UNIQUE\n"
                       "      unique case ( 1'b1 )\n"
                       "`else\n"
                       "      case ( 1'b1 ) // sysnthesis parallel_case\n"
                       "`endif\n") != std::string::npos);
  CHECK(macroText.find("`NO_UNIQUE") == std::string::npos);
  INFO(verilogElaborationError(macroText));
  CHECK(verilogElaborationError(macroText).empty());

  Options eliminate;
  eliminate.caseModifier = CaseModifier::Eliminate;
  const std::string eliminated = lowerText(source, "fsmcasemode", eliminate);
  CHECK(eliminated.find("unique") == std::string::npos);
  CHECK(eliminated.find("      case (1'b1)") != std::string::npos);
  INFO(verilogElaborationError(eliminated));
  CHECK(verilogElaborationError(eliminated).empty());
}

TEST_CASE("instance expansion is unchanged in verilog mode", "[lower][verilog]") {
  const std::string v = lowerText(
      "moda u ( .i1(a), .i2(b), .o1(o) );\n", "veriloginst");

  const std::string normalized = normalize(v);
  CHECK(normalized.find(normalize("moda u ( .i1(a), .i2(b), .o1(o) );")) !=
        std::string::npos);
  CHECK(v.find("   input wire a;") != std::string::npos);
  CHECK(v.find("   input wire b;") != std::string::npos);
  CHECK(v.find("   output wire o;") != std::string::npos);
  INFO(verilogElaborationError(v, fixtureSource("moda.sv")));
  CHECK(verilogElaborationError(v, fixtureSource("moda.sv")).empty());
}

TEST_CASE("an interface port is a fatal verilog diagnostic", "[lower][verilog]") {
  const std::string source =
      "input i;\n"
      "output o;\n"
      "ifc_bus.master bus;\n";
  test::MetaHDLParser parser(source, "ifcbad.mhdl");
  test::InferFixture fixture;
  auto& module = parser.module();
  REQUIRE_FALSE(parser.hasErrors());
  auto inferred = infer::inferModule(module, "ifcbad", fixture.db());

  try {
    (void)lower::lowerToVerilog(module, inferred, Options{});
    FAIL("an interface port must not be emitted as Verilog-2001");
  }
  catch (const lower::LowerError& error) {
    CHECK(error.diagnostic().code == "mhdl::verilog-unsupported");
    CHECK(error.diagnostic().location.offset() == source.rfind("bus"));
    CHECK(std::string(error.what()).find("interface") != std::string::npos);
    CHECK(std::string(error.what()).find("bus") != std::string::npos);
  }
}

TEST_CASE("a user-defined port type is a fatal verilog diagnostic",
          "[lower][verilog]") {
  const std::string source =
      "input pair_t p;\n"
      "output o;\n"
      "assign o = p.lo[0];\n";
  test::MetaHDLParser parser(source, "udtbad.mhdl");
  test::InferFixture fixture;
  auto& module = parser.module();
  REQUIRE_FALSE(parser.hasErrors());
  auto inferred = infer::inferModule(module, "udtbad", fixture.db());

  try {
    (void)lower::lowerToVerilog(module, inferred, Options{});
    FAIL("a user-defined port type must not be emitted as Verilog-2001");
  }
  catch (const lower::LowerError& error) {
    CHECK(error.diagnostic().code == "mhdl::verilog-unsupported");
    CHECK(error.diagnostic().location.offset() == source.find("p;"));
    CHECK(std::string(error.what()).find("pair_t") != std::string::npos);
  }
}

TEST_CASE("an unnamed-block declaration is a fatal verilog diagnostic",
          "[lower][verilog]") {
  const std::string source =
      "input i;\n"
      "output o;\n"
      "always_comb begin\n"
      "  logic tmp;\n"
      "  tmp = i;\n"
      "  o = tmp;\n"
      "end\n";
  test::MetaHDLParser parser(source, "unnamedbad.mhdl");
  test::InferFixture fixture;
  auto& module = parser.module();
  REQUIRE_FALSE(parser.hasErrors());
  auto inferred = infer::inferModule(module, "unnamedbad", fixture.db());

  try {
    (void)lower::lowerToVerilog(module, inferred, Options{});
    FAIL("a declaration in an unnamed block is illegal Verilog-2001");
  }
  catch (const lower::LowerError& error) {
    CHECK(error.diagnostic().code == "mhdl::verilog-unsupported");
    CHECK(error.diagnostic().location.offset() == source.find("logic"));
    CHECK(std::string(error.what()).find("unnamed procedural block") !=
          std::string::npos);
  }
}

TEST_CASE("a type parameter is a fatal verilog diagnostic", "[lower][verilog]") {
  const std::string source =
      "parameter type T = logic [3:0];\n"
      "input i;\n"
      "output o;\n"
      "assign o = i;\n";
  test::MetaHDLParser parser(source, "typeparambad.mhdl");
  test::InferFixture fixture;
  auto& module = parser.module();
  REQUIRE_FALSE(parser.hasErrors());
  auto inferred = infer::inferModule(module, "typeparambad", fixture.db());

  try {
    (void)lower::lowerToVerilog(module, inferred, Options{});
    FAIL("a type parameter must not be emitted as Verilog-2001");
  }
  catch (const lower::LowerError& error) {
    CHECK(error.diagnostic().code == "mhdl::verilog-unsupported");
    CHECK(std::string(error.what()).find("type parameter") != std::string::npos);
  }
}

TEST_CASE("a declaration initializer is a fatal verilog diagnostic",
          "[lower][verilog]") {
  const std::string source =
      "input i;\n"
      "output o;\n"
      "logic tmp = 1'b0;\n"
      "assign o = tmp & i;\n";
  test::MetaHDLParser parser(source, "initbad.mhdl");
  test::InferFixture fixture;
  auto& module = parser.module();
  REQUIRE_FALSE(parser.hasErrors());
  auto inferred = infer::inferModule(module, "initbad", fixture.db());

  try {
    (void)lower::lowerToVerilog(module, inferred, Options{});
    FAIL("a declaration initializer must not be emitted as Verilog-2001");
  }
  catch (const lower::LowerError& error) {
    CHECK(error.diagnostic().code == "mhdl::verilog-unsupported");
    CHECK(std::string(error.what()).find("initializer") != std::string::npos);
  }
}

TEST_CASE("unpacked dimensions are a fatal verilog diagnostic", "[lower][verilog]") {
  const std::string source =
      "input [7:0] i [3:0];\n"
      "output o;\n"
      "assign o = i[0][0];\n";
  test::MetaHDLParser parser(source, "dimensionsbad.mhdl");
  test::InferFixture fixture;
  auto& module = parser.module();
  REQUIRE_FALSE(parser.hasErrors());
  auto inferred = infer::inferModule(module, "dimensionsbad", fixture.db());

  try {
    (void)lower::lowerToVerilog(module, inferred, Options{});
    FAIL("unpacked dimensions must not be emitted as Verilog-2001");
  }
  catch (const lower::LowerError& error) {
    CHECK(error.diagnostic().code == "mhdl::verilog-unsupported");
    CHECK(std::string(error.what()).find("unpacked dimensions") != std::string::npos);
  }
}

TEST_CASE("verilog lowering is deterministic", "[lower][verilog]") {
  const std::string source =
      "input clk;\n"
      "input rst_n;\n"
      "input req;\n"
      "output ack;\n"
      "fsm f, clk, rst_n;\n"
      "ack = 1'b0;\n"
      "IDLE: begin\n"
      "   if ( req ) goto IDLE;\n"
      "end\n"
      "endfsm\n";
  CHECK(lowerText(source, "deterministic") == lowerText(source, "deterministic"));
}

TEST_CASE("a mixed procedural/continuous driver is a fatal verilog diagnostic",
          "[lower][verilog]") {
  const std::string source =
      "input c;\n"
      "input d;\n"
      "output q;\n"
      "assign q = c;\n"
      "always_comb begin\n"
      "  q = d;\n"
      "end\n";
  test::MetaHDLParser parser(source, "mixedbad.mhdl");
  test::InferFixture fixture;
  auto& module = parser.module();
  REQUIRE_FALSE(parser.hasErrors());
  auto inferred = infer::inferModule(module, "mixedbad", fixture.db());

  try {
    (void)lower::lowerToVerilog(module, inferred, Options{});
    FAIL("a mixed driver cannot be declared wire or reg");
  }
  catch (const lower::LowerError& error) {
    CHECK(error.diagnostic().code == "mhdl::verilog-unsupported");
    CHECK(std::string(error.what()).find("wire or reg") != std::string::npos);
  }
}

TEST_CASE("assume property is a fatal verilog diagnostic", "[lower][verilog]") {
  checkVerilogUnsupported(
      "input i;\n"
      "output o;\n"
      "always_comb begin\n"
      "  o = i;\n"
      "  assume property (i);\n"
      "end\n",
      "assumeproperty", "assume", "assume");
}

TEST_CASE("cover property is a fatal verilog diagnostic", "[lower][verilog]") {
  checkVerilogUnsupported(
      "input i;\n"
      "output o;\n"
      "always_comb begin\n"
      "  o = i;\n"
      "  cover property (i);\n"
      "end\n",
      "coverproperty", "cover", "cover");
}

TEST_CASE("immediate assume and cover are fatal verilog diagnostics",
          "[lower][verilog]") {
  const std::string prefix =
      "input i;\n"
      "output o;\n"
      "always_comb begin\n"
      "  o = i;\n"
      "  ";
  SECTION("assume") {
    checkVerilogUnsupported(prefix + "assume (i);\nend\n", "immediateassume",
                            "assume", "assume");
  }
  SECTION("cover") {
    checkVerilogUnsupported(prefix + "cover (i);\nend\n", "immediatecover",
                            "cover", "cover");
  }
}

TEST_CASE("unique0 is a fatal verilog diagnostic", "[lower][verilog]") {
  SECTION("case") {
    checkVerilogUnsupported(
        "input i;\n"
        "output o;\n"
        "always_comb begin\n"
        "  unique0 case (i)\n"
        "    1'b0: o = 1'b0;\n"
        "    default: o = 1'b1;\n"
        "  endcase\n"
        "end\n",
        "unique0case", "unique0", "case modifier");
  }
  SECTION("if") {
    checkVerilogUnsupported(
        "input i;\n"
        "output o;\n"
        "always_comb begin\n"
        "  unique0 if (i) o = 1'b1;\n"
        "  else o = 1'b0;\n"
        "end\n",
        "unique0if", "unique0", "if modifier");
  }
}

TEST_CASE("case inside and case matches are fatal verilog diagnostics",
          "[lower][verilog]") {
  SECTION("inside") {
    checkVerilogUnsupported(
        "input i;\n"
        "output o;\n"
        "always_comb begin\n"
        "  case (i) inside\n"
        "    1'b0: o = 1'b0;\n"
        "    default: o = 1'b1;\n"
        "  endcase\n"
        "end\n",
        "caseinside", "inside", "inside");
  }
  SECTION("matches") {
    checkVerilogUnsupported(
        "input i;\n"
        "output o;\n"
        "always_comb begin\n"
        "  case (i) matches\n"
        "    1'b0: o = 1'b0;\n"
        "    default: o = 1'b1;\n"
        "  endcase\n"
        "end\n",
        "casematches", "matches", "matches");
  }
}

TEST_CASE("break, continue and return are fatal verilog diagnostics",
          "[lower][verilog]") {
  const std::string prefix =
      "input i;\n"
      "output o;\n"
      "always_comb begin\n"
      "  forever begin\n"
      "    ";
  SECTION("break") {
    checkVerilogUnsupported(prefix + "break;\n  end\n  o = i;\nend\n",
                            "breakbad", "break", "break");
  }
  SECTION("continue") {
    checkVerilogUnsupported(prefix + "continue;\n  end\n  o = i;\nend\n",
                            "continuebad", "continue", "continue");
  }
  SECTION("return") {
    checkVerilogUnsupported(
        "input [7:0] i;\n"
        "output [7:0] o;\n"
        "function [7:0] f;\n"
        "  input [7:0] x;\n"
        "  f = x;\n"
        "  return f;\n"
        "endfunction\n"
        "assign o = f(i);\n",
        "returnbad", "return", "return");
  }
}

TEST_CASE("an ANSI-style subroutine port list is a fatal verilog diagnostic",
          "[lower][verilog]") {
  SECTION("function input") {
    checkVerilogUnsupported(
        "input [7:0] i;\n"
        "output [7:0] o;\n"
        "function [7:0] f(input logic [7:0] x);\n"
        "  f = x;\n"
        "endfunction\n"
        "assign o = f(i);\n",
        "ansifunction", "input logic", "ANSI-style");
  }
  SECTION("task output") {
    checkVerilogUnsupported(
        "input a;\n"
        "output b;\n"
        "task t(output logic y);\n"
        "  y = a;\n"
        "endtask\n",
        "ansitask", "output logic", "ANSI-style");
  }
}

TEST_CASE("an SV-only parameter default is a fatal verilog diagnostic",
          "[lower][verilog]") {
  SECTION("'0") {
    checkVerilogUnsupported(
        "parameter [3:0] P = '0;\n"
        "input i;\n"
        "output o;\n"
        "assign o = i;\n",
        "paramzero", "'0", "unbased unsized literal");
  }
  SECTION("'1") {
    checkVerilogUnsupported(
        "parameter [3:0] P = '1;\n"
        "input i;\n"
        "output o;\n"
        "assign o = i;\n",
        "paramone", "'1", "unbased unsized literal");
  }
}

TEST_CASE("a named-block declaration initializer is a fatal verilog diagnostic",
          "[lower][verilog]") {
  checkVerilogUnsupported(
      "input i;\n"
      "output o;\n"
      "always_comb begin : blk\n"
      "  logic tmp = 1'b0;\n"
      "  tmp = i;\n"
      "  o = tmp;\n"
      "end\n",
      "namedinitbad", "logic", "declaration initializer");
}

TEST_CASE("a for-init declaration is a fatal verilog diagnostic",
          "[lower][verilog]") {
  checkVerilogUnsupported(
      "input i;\n"
      "output o;\n"
      "always_comb begin : blk\n"
      "  for (logic j = 1'b0; j < 1'b1; j = j + 1'b1) begin\n"
      "    o = j;\n"
      "  end\n"
      "end\n",
      "forinitbad", "logic", "for loop initializer");
}

TEST_CASE("verilog preserves declared packed ranges", "[lower][verilog][range]") {
  const std::string v = lowerText(
      "input [15:8] a;\n"
      "output [0:7] y;\n"
      "logic [15:8] w;\n"
      "assign w = a;\n"
      "assign y = w;\n",
      "verilogranges");

  CHECK(v.find("   input wire [15:8] a;") != std::string::npos);
  CHECK(v.find("   output wire [0:7] y;") != std::string::npos);
  CHECK(v.find("   wire [15:8] w;") != std::string::npos);
  INFO(verilogElaborationError(v));
  CHECK(verilogElaborationError(v).empty());
}
