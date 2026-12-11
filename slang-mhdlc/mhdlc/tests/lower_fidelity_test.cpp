#include <catch2/catch_test_macros.hpp>

#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>

#include "infer_test_util.hh"
#include "lower_test_util.hh"
#include "mhdlc/lower/lower.hh"

namespace {

using namespace mhdlc;

std::string lowerText(std::string_view text, std::string_view name) {
  test::MetaHDLParser parser(text, std::string(name) + ".mhdl");
  test::InferFixture fixture;
  auto& module = parser.module();
  REQUIRE_FALSE(parser.hasErrors());
  auto inferred = infer::inferModule(module, std::string(name), fixture.db());
  INFO(test::diagnosticSummary(inferred.diagnostics));
  REQUIRE(test::unexpectedDiagnostics(inferred.diagnostics).empty());
  Options options;
  // Goldens predate `line directives; -L keeps them byte-identical.
  options.noLineDirective = true;
  return lower::lowerToSystemVerilog(module, inferred, options);
}

std::string fixtureSource(std::string_view name) {
  std::ifstream file(std::string(MHDLC_FIXTURE_DIR) + "/infer/" + std::string(name));
  if (!file)
    throw std::runtime_error("cannot open fixture " + std::string(name));
  std::stringstream buffer;
  buffer << file.rdbuf();
  return buffer.str();
}

} // namespace

TEST_CASE("unmodified members keep blank lines, comments and alignment",
          "[lower][fidelity]") {
  const std::string sv = lowerText(
      "input i;\n"
      "output logic o;\n"
      "output logic o2;\n"
      "output logic o3;\n"
      "\n"
      "always_comb begin\n"
      "  // keep this comment\n"
      "\n"
      "  o = i; // inline\n"
      "end\n"
      "\n"
      "assign o2 = i; // before control\n"
      "metahdl message \"consumed\";\n"
      "assign o3 = i; // attach\n",
      "fidelity");

  // A blank line inside an unmodified block survives: SyntaxPrinter is
  // configured with setSquashNewlines(false) (the vendored default collapses
  // consecutive EndOfLine trivia; no vendored change was needed).
  CHECK(sv.find("always_comb begin\n"
                "  // keep this comment\n"
                "\n"
                "  o = i; // inline\n"
                "end\n") != std::string::npos);
  // Unmodified members are not re-indented: source column 0 is kept.
  CHECK(sv.find("   always_comb begin") == std::string::npos);
  // A blank line between two members survives. The trailing comment before the
  // consumed `metahdl` member and the comment after the last member (carried by
  // the EOF token) both survive as well.
  CHECK(sv.find("end\n"
                "\n"
                "assign o2 = i; // before control\n"
                "assign o3 = i; // attach\n") != std::string::npos);

  INFO(test::elaborationError(sv));
  CHECK(test::elaborationError(sv).empty());
}

TEST_CASE("lowered blocks keep leading, item and trailing comments",
          "[lower][fidelity]") {
  const std::string sv = lowerText(
      "input clk;\n"
      "input rst_n;\n"
      "input i1;\n"
      "input i2;\n"
      "output logic q;\n"
      "output logic ack;\n"
      "output logic o;\n"
      "\n"
      "// about ff\n"
      "ff clk, rst_n; // ff header\n"
      "  // ff item lead\n"
      "  q, i1, 1'b0; // ff item tail\n"
      "endff\n"
      "\n"
      "// about fsm\n"
      "fsm f, clk, rst_n; // fsm header\n"
      "// about idle\n"
      "IDLE: goto WORK; // goto tail\n"
      "// about work\n"
      "WORK: begin\n"
      "  ack = 1'b1; // ack comment\n"
      "  goto IDLE;\n"
      "end // state end tail\n"
      "endfsm\n"
      "\n"
      "// about instance\n"
      "moda u ( .i1(i1), .i2(i2), .o1(o) ); // inst tail\n",
      "fidelity2");

  // ff: leading block comment, header trailing comment, item leading comment
  // and item trailing comment. The item comment is printed on both the reset
  // and the non-reset assignment.
  CHECK(sv.find("// about ff\n"
                "   always_ff @(posedge clk or negedge rst_n) // ff header\n") !=
        std::string::npos);
  CHECK(sv.find("         // ff item lead\n"
                "         q <= 1'b0; // ff item tail\n") != std::string::npos);
  CHECK(sv.find("         q <= i1; // ff item tail\n") != std::string::npos);

  // fsm: header comment, comments above state labels, and trailing comments
  // after a bare `goto` (the W4a fidelity gap) and after a state's `end`.
  CHECK(sv.find("// about fsm\n"
                "   always_ff @(posedge clk or negedge rst_n) // fsm header\n") !=
        std::string::npos);
  CHECK(sv.find("         // about idle\n"
                "         f_cs[_IDLE_] : f_ns = WORK; // goto tail\n") !=
        std::string::npos);
  CHECK(sv.find("         // about work\n"
                "         f_cs[_WORK_] : begin\n") != std::string::npos);
  CHECK(sv.find("end // state end tail\n") != std::string::npos);
  CHECK(sv.find("ack = 1'b1; // ack comment\n") != std::string::npos);

  // instance: leading comment plus the comment after its terminating `;`.
  CHECK(sv.find("// about instance\n"
                "   moda u (\n") != std::string::npos);
  CHECK(sv.find("   ); // inst tail\n") != std::string::npos);

  const std::string full = fixtureSource("moda.sv") + "\n" + sv;
  INFO(test::elaborationError(full));
  CHECK(test::elaborationError(full).empty());
}

TEST_CASE("a multi-line trailing comment does not truncate the next statement",
          "[lower][fidelity]") {
  // The block comment belongs to statement 1's synthesized line; stripping
  // statement 2's text at a raw newline would cut it inside the comment and
  // leave `more */` as stray SystemVerilog.
  const std::string sv = lowerText(
      "input clk;\n"
      "input rst_n;\n"
      "input d;\n"
      "output logic q;\n"
      "output logic x2;\n"
      "fsm f, clk, rst_n;\n"
      "q = 1'b0; /* between\n"
      "more */\n"
      "x2 = d;\n"
      "IDLE: begin\n"
      "   goto IDLE;\n"
      "end\n"
      "endfsm\n",
      "fsmmultilinecomment");

  CHECK(sv.find("      q = 1'b0; /* between\n"
                "more */\n"
                "      x2 = d;\n") != std::string::npos);
  // The comment is emitted once, as the trailing comment of statement 1, and
  // no truncated tail leaks into statement 2.
  const auto occurrences = [&sv](std::string_view needle) {
    size_t count = 0;
    for (size_t pos = sv.find(needle); pos != std::string::npos;
         pos = sv.find(needle, pos + needle.size()))
      ++count;
    return count;
  };
  CHECK(occurrences("/* between") == 1);
  CHECK(occurrences("more */") == 1);

  INFO(test::elaborationError(sv));
  CHECK(test::elaborationError(sv).empty());
}

TEST_CASE("a prologue statement split across lines keeps all of its text",
          "[lower][fidelity]") {
  // The second prologue statement starts on the first statement's physical
  // line but continues on the next one: stripping at a raw newline would drop
  // `x2 =` and leave a stray `d;` statement.
  const std::string sv = lowerText(
      "input clk;\n"
      "input rst_n;\n"
      "input d;\n"
      "output logic q;\n"
      "output logic x2;\n"
      "fsm f, clk, rst_n;\n"
      "q = 1'b0; x2 =\n"
      "   d;\n"
      "IDLE: begin\n"
      "   goto IDLE;\n"
      "end\n"
      "endfsm\n",
      "fsmsplitstatement");

  CHECK(sv.find("      q = 1'b0;\n"
                "      x2 =\n"
                "        d;\n") != std::string::npos);
  CHECK(sv.find("\n      d;\n") == std::string::npos);

  INFO(test::elaborationError(sv));
  CHECK(test::elaborationError(sv).empty());
}

TEST_CASE("fsm prologue comments are emitted exactly once", "[lower][fidelity]") {
  const std::string sv = lowerText(
      "input clk;\n"
      "input rst_n;\n"
      "input d;\n"
      "output logic q;\n"
      "output logic x2;\n"
      "fsm f, clk, rst_n; // fsm header\n"
      "// prologue lead\n"
      "q = 1'b0; // note a\n"
      "/* between */\n"
      "x2 = d; // note b\n"
      "IDLE: begin\n"
      "   goto IDLE;\n"
      "end\n"
      "endfsm\n",
      "fsmprologue");

  // The header comment moves to the always_ff line; the genuine leading
  // comment of the first statement stays above it.
  CHECK(sv.find("always_ff @(posedge clk or negedge rst_n) // fsm header\n") !=
        std::string::npos);
  CHECK(sv.find("   always_comb begin\n"
                "      // prologue lead\n"
                "      q = 1'b0; // note a\n"
                "      /* between */\n"
                "      x2 = d; // note b\n") != std::string::npos);

  // Statement i's trailing comment is attached to line i; statement i+1's text
  // starts with the remainder of that line by construction. It must not be
  // printed a second time as leading trivia, while the block comment between
  // the two assignments belongs to the second statement and is kept.
  const auto occurrences = [&sv](std::string_view needle) {
    size_t count = 0;
    for (size_t pos = sv.find(needle); pos != std::string::npos;
         pos = sv.find(needle, pos + needle.size()))
      ++count;
    return count;
  };
  CHECK(occurrences("// note a") == 1);
  CHECK(occurrences("/* between */") == 1);
  CHECK(occurrences("// note b") == 1);
  CHECK(occurrences("// prologue lead") == 1);
  CHECK(occurrences("// fsm header") == 1);

  INFO(test::elaborationError(sv));
  CHECK(test::elaborationError(sv).empty());
}
