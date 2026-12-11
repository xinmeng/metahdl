#include <catch2/catch_test_macros.hpp>

#include <cctype>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "infer_test_util.hh"
#include "lower_test_util.hh"
#include "mhdlc/lower/lower.hh"

namespace {

using namespace mhdlc;

/// Golden comparisons normalize whitespace and indentation only (the plan
/// allows this for the manual examples); token order and every token itself
/// are compared exactly.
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

/// Reads one fixture module, concatenates it with the lowered output and
/// elaborates the pair. Instance goldens must elaborate against their real
/// module definitions, including the parameterized port widths.
std::string elaborationErrorWith(std::string_view dependency,
                                 std::string_view lowered) {
  return test::elaborationError(fixtureSource(dependency) + "\n" + std::string(lowered),
                                "lowered_inst.sv");
}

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

} // namespace

TEST_CASE("instance connection rules expand to explicit ports", "[lower][inst]") {
  const std::string sv = lowerText(
      "moda;\n"
      "moda x1_moda ( x1_ + );\n"
      "moda x2_moda ( x2_ + , + _22 );\n"
      "moda x3_moda ( \"s/o/out/g\", \"s/i/in/g\" );\n",
      "insta");

  const std::string normalized = normalize(sv);
  // Default connection uses same-name nets and the default `x_<module>` name.
  CHECK(normalized.find(normalize(
      "moda x_moda ( .i1(i1), .i2(i2), .o1(o1) );")) != std::string::npos);
  // Prefix and prefix+suffix rules.
  CHECK(normalized.find(normalize(
      "moda x1_moda ( .i1(x1_i1), .i2(x1_i2), .o1(x1_o1) );")) !=
        std::string::npos);
  CHECK(normalized.find(normalize(
      "moda x2_moda ( .i1(x2_i1_22), .i2(x2_i2_22), .o1(x2_o1_22) );")) !=
        std::string::npos);
  // Perl-style global substitution on every port name.
  CHECK(normalized.find(normalize(
      "moda x3_moda ( .i1(in1), .i2(in2), .o1(out1) );")) !=
        std::string::npos);

  // The rule-generated nets are inferred ports with inherited directions.
  CHECK(sv.find("input logic x1_i1;") != std::string::npos);
  CHECK(sv.find("output logic x1_o1;") != std::string::npos);
  CHECK(sv.find("input logic in1;") != std::string::npos);
  CHECK(sv.find("output logic out1;") != std::string::npos);
  // No MetaHDL rule syntax leaks into the output.
  CHECK(sv.find(" +") == std::string::npos);
  CHECK(sv.find("\"s/") == std::string::npos);

  INFO(elaborationErrorWith("moda.sv", sv));
  CHECK(elaborationErrorWith("moda.sv", sv).empty());
}

TEST_CASE("explicit connections mix with rules and are renamed by them",
          "[lower][inst]") {
  // Legacy mhdlc applies prefix/suffix/regex rules to explicitly connected
  // nets too: `.i1(a)` becomes `.i1(x_a_y)` after `x_ +` and `+ _y`.
  const std::string sv = lowerText(
      "moda x4_moda ( .i1(a), .o1(b), x_ +, + _y );\n", "instb");

  const std::string normalized = normalize(sv);
  CHECK(normalized.find(normalize(
      "moda x4_moda ( .i1(x_a_y), .i2(x_i2_y), .o1(x_b_y) );")) !=
        std::string::npos);
  CHECK(sv.find("input logic x_a_y;") != std::string::npos);
  CHECK(sv.find("output logic x_b_y;") != std::string::npos);
  CHECK(sv.find("input logic x_i2_y;") != std::string::npos);

  INFO(elaborationErrorWith("moda.sv", sv));
  CHECK(elaborationErrorWith("moda.sv", sv).empty());
}

TEST_CASE("instance parameter overrides keep CST form and drive port widths",
          "[lower][inst]") {
  const std::string sv = lowerText(
      "parameter SETA = 8;\n"
      "parameter SETB = 9;\n"
      "modc #( .A(2), .B(3) ) x0_modc ( x0_ + );\n"
      "modc #( SETA, SETB ) x1_modc;\n"
      "modc #( A = SETA ) x2_modc ( x2_ +, .o1(x2_o1[12:0]) );\n",
      "instc");

  const std::string normalized = normalize(sv);
  // Named, positional and MetaHDL `A = expr` overrides in source order.
  CHECK(normalized.find(normalize(
      "modc #(.A(2), .B(3)) x0_modc ( .i1(x0_i1), .i2(x0_i2), .o1(x0_o1) );")) !=
        std::string::npos);
  CHECK(normalized.find(normalize(
      "modc #(SETA, SETB) x1_modc ( .i1(i1), .i2(i2), .o1(o1) );")) !=
        std::string::npos);
  CHECK(normalized.find(normalize(
      "modc #(.A(SETA)) x2_modc ( .i1(x2_i1), .i2(x2_i2), .o1(x2_o1[12:0]) );")) !=
        std::string::npos);

  // Widths come from W3's instance-port constraints (parameter overrides are
  // already substituted there; lowering does not re-evaluate them).
  CHECK(sv.find("input logic [1:0] x0_i1;") != std::string::npos);
  CHECK(sv.find("input logic [2:0] x0_i2;") != std::string::npos);
  CHECK(sv.find("output logic [4:0] x0_o1;") != std::string::npos);
  CHECK(sv.find("input logic [SETA - 1:0] i1;") != std::string::npos);
  CHECK(sv.find("input logic [SETB - 1:0] i2;") != std::string::npos);
  CHECK(sv.find("output logic [SETA + SETB - 1:0] o1;") !=
        std::string::npos);
  CHECK(sv.find("output logic [12:0] x2_o1;") != std::string::npos);

  INFO(elaborationErrorWith("modc.sv", sv));
  CHECK(elaborationErrorWith("modc.sv", sv).empty());
}

TEST_CASE("numeric regex results become literal connections", "[lower][inst]") {
  // Legacy mhdlc prints the replaced literal for a numeric regex result and
  // leaves an empty result unconnected. W3 carries both meanings through.
  const std::string sv = lowerText(
      "moda u ( \"s/i1/1'b0/g\", \"s/i2//g\" );\n", "instconst");

  const std::string normalized = normalize(sv);
  CHECK(normalized.find(normalize(
      "moda u ( .i1(1'b0), .i2(), .o1(o1) );")) != std::string::npos);
  // The replaced ports are not inferred nets.
  CHECK(sv.find("input logic i1;") == std::string::npos);
  CHECK(sv.find("input logic i2;") == std::string::npos);

  INFO(elaborationErrorWith("moda.sv", sv));
  CHECK(elaborationErrorWith("moda.sv", sv).empty());
}

TEST_CASE("an explicit connection overrides an earlier rule for the same port",
          "[lower][inst]") {
  // Rules are not ordered against the explicit connection list: they rewrite
  // the defaults, and `.i1(a)` must fully replace the rule's constant.
  const std::string sv = lowerText(
      "moda u ( \"s/i1/1'b0/g\", .i1(a) );\n", "instexplicit");

  const std::string normalized = normalize(sv);
  CHECK(normalized.find(normalize(
      "moda u ( .i1(a), .i2(i2), .o1(o1) );")) != std::string::npos);
  CHECK(sv.find("1'b0") == std::string::npos);
  CHECK(sv.find("input logic a;") != std::string::npos);
  CHECK(sv.find("input logic i1;") == std::string::npos);

  INFO(elaborationErrorWith("moda.sv", sv));
  CHECK(elaborationErrorWith("moda.sv", sv).empty());
}

TEST_CASE("an explicit empty connection cancels an earlier rule", "[lower][inst]") {
  const std::string sv = lowerText(
      "moda u ( \"s/i1/1'b0/g\", .i1() );\n", "instexplicitempty");

  const std::string normalized = normalize(sv);
  CHECK(normalized.find(normalize(
      "moda u ( .i1(), .i2(i2), .o1(o1) );")) != std::string::npos);
  CHECK(sv.find("1'b0") == std::string::npos);
  CHECK(sv.find("input logic i1;") == std::string::npos);

  INFO(elaborationErrorWith("moda.sv", sv));
  CHECK(elaborationErrorWith("moda.sv", sv).empty());
}

TEST_CASE("a bare module declaration expands as an instance", "[lower][inst]") {
  // `moda u;` parses as a data declaration; W3's ModuleDB fallback recognises
  // it as an instance with default connections.
  const std::string sv = lowerText("moda u;\n", "instdecl");
  CHECK(normalize(sv).find(normalize(
      "moda u ( .i1(i1), .i2(i2), .o1(o1) );")) != std::string::npos);
  INFO(elaborationErrorWith("moda.sv", sv));
  CHECK(elaborationErrorWith("moda.sv", sv).empty());
}

TEST_CASE("interface ports support explicit instance connections", "[lower][inst]") {
  const std::string sv = lowerText(
      "input i;\n"
      "output o;\n"
      "ifc_bus.master bus;\n"
      "ifc_user u ( .i(i), .o(o), .bus(bus) );\n",
      "ifctop");

  CHECK(sv.find("ifc_bus.master bus;") != std::string::npos);
  CHECK(normalize(sv).find(normalize(
      "ifc_user u ( .bus(bus), .i(i), .o(o) );")) != std::string::npos);

  // M1 only resolves explicit `.port(interface_instance)` connections; the
  // modport is printed from the port declaration but not validated (M2).
  const std::string dependencies =
      "interface ifc_bus;\n"
      "  logic req;\n"
      "  modport master(input req);\n"
      "endinterface\n" +
      fixtureSource("ifc_user.sv");
  INFO(test::elaborationError(dependencies + "\n" + sv));
  CHECK(test::elaborationError(dependencies + "\n" + sv).empty());
}

TEST_CASE("an unknown instance module is a fatal lowering diagnostic",
          "[lower][inst]") {
  test::MetaHDLParser parser("nope u ( .a(b) );\n", "instbad.mhdl");
  test::InferFixture fixture;
  auto& module = parser.module();
  REQUIRE_FALSE(parser.hasErrors());
  auto inferred = infer::inferModule(module, "instbad", fixture.db());

  bool sawInferenceWarning = false;
  for (const auto& diagnostic : inferred.diagnostics) {
    if (diagnostic.code == "mhdl::infer.unknown-module")
      sawInferenceWarning = true;
  }
  CHECK(sawInferenceWarning);

  try {
    (void)lower::lowerToSystemVerilog(module, inferred, Options{});
    FAIL("lowering an unknown module must throw LowerError");
  }
  catch (const lower::LowerError& error) {
    CHECK(error.diagnostic().code == "mhdl::lower.unknown-module");
    CHECK(std::string(error.what()).find("nope") != std::string::npos);
  }
}
