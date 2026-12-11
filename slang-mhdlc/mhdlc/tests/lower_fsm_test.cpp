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

TEST_CASE("fsm lowers like the manual cmdrx example", "[lower][fsm]") {
  const std::string sv = lowerText(
      "input clk;\n"
      "input rst_n;\n"
      "input pim_cm_req;\n"
      "input pim_cm_eof;\n"
      "output logic cm_pim_ack;\n"
      "fsm cmdrx, clk, rst_n;\n"
      "\n"
      "cm_pim_ack = 1'b0;\n"
      "\n"
      "IDLE: begin\n"
      "   if ( pim_cm_req ) begin\n"
      "      cm_pim_ack = 1'b1;\n"
      "      goto DATA;\n"
      "   end\n"
      "   else begin\n"
      "      goto IDLE;\n"
      "   end\n"
      "end\n"
      "\n"
      "DATA: begin\n"
      "   cm_pim_ack = 1'b1;\n"
      "   if ( pim_cm_eof ) begin\n"
      "      cm_pim_ack = 1'b0;\n"
      "      goto IDLE;\n"
      "   end\n"
      "   else\n"
      "     begin\n"
      "        goto DATA;\n"
      "     end\n"
      "end\n"
      "\n"
      "endfsm\n",
      "cmdrx");

  const std::string expected = R"(
module cmdrx (
   clk,
   cm_pim_ack,
   pim_cm_eof,
   pim_cm_req,
   rst_n
);

   input logic clk;
   output logic cm_pim_ack;
   input logic pim_cm_eof;
   input logic pim_cm_req;
   input logic rst_n;

   const logic [1:0] DATA = 2'b10;
   const logic [1:0] IDLE = 2'b01;
   const int _DATA_ = 1;
   const int _IDLE_ = 0;
   logic [1:0] cmdrx_cs;
   logic [1:0] cmdrx_ns;

   always_ff @(posedge clk or negedge rst_n)
      if (!rst_n) begin
         cmdrx_cs <= IDLE;
      end
      else begin
         cmdrx_cs <= cmdrx_ns;
      end

   always_comb begin
      cm_pim_ack = 1'b0;
      unique case (1'b1)
         cmdrx_cs[_IDLE_] : begin
            if ( pim_cm_req ) begin
               cm_pim_ack = 1'b1;
               cmdrx_ns = DATA;
            end
            else begin
               cmdrx_ns = IDLE;
            end
         end
         cmdrx_cs[_DATA_] : begin
            cm_pim_ack = 1'b1;
            if ( pim_cm_eof ) begin
               cm_pim_ack = 1'b0;
               cmdrx_ns = IDLE;
            end
            else begin
               cmdrx_ns = DATA;
            end
         end
         default: cmdrx_ns = 2'hX;
      endcase
   end

endmodule
)";
  CHECK(normalize(sv) == normalize(expected));
  INFO(test::elaborationError(sv));
  CHECK(test::elaborationError(sv).empty());
}

TEST_CASE("fsm_nc omits the sequential block", "[lower][fsm]") {
  const std::string sv = lowerText(
      "input clk;\n"
      "input rst_n;\n"
      "input d;\n"
      "output logic q;\n"
      "fsm_nc f, clk, rst_n;\n"
      "q = 1'b0;\n"
      "S1: begin\n"
      "   q = d;\n"
      "   goto S1;\n"
      "end\n"
      "endfsm\n",
      "fsmnc");

  const std::string normalized = normalize(sv);
  // Declarations are still generated for the hand-written sequential block.
  CHECK(normalized.find("const logic [0:0] S1 = 1'b1;") != std::string::npos);
  CHECK(normalized.find("const int _S1_ = 0;") != std::string::npos);
  CHECK(normalized.find("logic [0:0] f_cs;") != std::string::npos);
  CHECK(normalized.find("logic [0:0] f_ns;") != std::string::npos);
  // No sequential part for fsm_nc.
  CHECK(normalized.find("always_ff") == std::string::npos);
  CHECK(normalized.find("f_ns = S1;") != std::string::npos);
  INFO(test::elaborationError(sv));
  CHECK(test::elaborationError(sv).empty());
}

TEST_CASE("bare fsm uses the default clock and reset", "[lower][fsm]") {
  const std::string sv = lowerText(
      "input d;\n"
      "output logic q;\n"
      "fsm f;\n"
      "S1: begin\n"
      "   q = d;\n"
      "   goto S1;\n"
      "end\n"
      "endfsm\n",
      "fsmdefault");

  const std::string normalized = normalize(sv);
  CHECK(normalized.find("input logic clock;") != std::string::npos);
  CHECK(normalized.find("input logic reset_n;") != std::string::npos);
  CHECK(normalized.find("always_ff @(posedge clock or negedge reset_n)") !=
        std::string::npos);
  CHECK(normalized.find("f_cs <= S1;") != std::string::npos);
  INFO(test::elaborationError(sv));
  CHECK(test::elaborationError(sv).empty());
}

TEST_CASE("fsm state order, encoding and declaration sorting", "[lower][fsm]") {
  const std::string sv = lowerText(
      "input clk;\n"
      "input rst;\n"
      "fsm f, clk, rst;\n"
      "IDLE: goto RUN;\n"
      "RUN: goto DONE;\n"
      "DONE: goto IDLE;\n"
      "endfsm\n",
      "fsmorder");

  const std::string normalized = normalize(sv);
  // Declaration order drives the one-hot encoding and the reset state ...
  CHECK(normalized.find("f_cs <= IDLE;") != std::string::npos);
  CHECK(normalized.find("const logic [2:0] IDLE = 3'b001;") != std::string::npos);
  CHECK(normalized.find("const logic [2:0] RUN = 3'b010;") != std::string::npos);
  CHECK(normalized.find("const logic [2:0] DONE = 3'b100;") != std::string::npos);
  CHECK(normalized.find("const int _IDLE_ = 0;") != std::string::npos);
  CHECK(normalized.find("const int _RUN_ = 1;") != std::string::npos);
  CHECK(normalized.find("const int _DONE_ = 2;") != std::string::npos);
  // ... while declarations are sorted by name like mhdlc's symbol table.
  const size_t doneDecl = normalized.find("const logic [2:0] DONE");
  const size_t idleDecl = normalized.find("const logic [2:0] IDLE");
  const size_t runDecl = normalized.find("const logic [2:0] RUN");
  CHECK(doneDecl < idleDecl);
  CHECK(idleDecl < runDecl);
  // Case items keep declaration order.
  const size_t idleCase = normalized.find("f_cs[_IDLE_]");
  const size_t runCase = normalized.find("f_cs[_RUN_]");
  const size_t doneCase = normalized.find("f_cs[_DONE_]");
  CHECK(idleCase < runCase);
  CHECK(runCase < doneCase);
  // Default branch uses the state width in hex.
  CHECK(normalized.find("default: f_ns = 3'hX;") != std::string::npos);
  INFO(test::elaborationError(sv));
  CHECK(test::elaborationError(sv).empty());
}

TEST_CASE("case modifier options leave SystemVerilog fsm output unchanged",
          "[lower][fsm]") {
  // --macro-case-modifier / --eliminate-case-modifier are -verilog policies
  // (legacy gates them on LEGACY_VERILOG_MODE); SV output always keeps
  // `unique`.
  const std::string source =
      "input clk;\n"
      "input rst_n;\n"
      "input req;\n"
      "output logic ack;\n"
      "fsm f, clk, rst_n;\n"
      "ack = 1'b0;\n"
      "IDLE: begin\n"
      "   if ( req ) goto IDLE;\n"
      "end\n"
      "endfsm\n";

  const std::string propagated = lowerText(source, "fsmpolicy");
  CHECK(propagated.find("unique case (1'b1)") != std::string::npos);

  Options macro;
  macro.caseModifier = CaseModifier::Macro;
  CHECK(lowerText(source, "fsmpolicy", macro) == propagated);

  Options eliminate;
  eliminate.caseModifier = CaseModifier::Eliminate;
  CHECK(lowerText(source, "fsmpolicy", eliminate) == propagated);
}
