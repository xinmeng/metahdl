#include <catch2/catch_test_macros.hpp>

#include <string>
#include <string_view>
#include <vector>

#include "infer_test_util.hh"
#include "mhdlc/ib_parser.hh"
#include "mhdlc/infer/infer.hh"
#include "mhdlc/infer/net_graph.hh"
#include "mhdlc/infer/params.hh"
#include "test_util.hh"

using namespace mhdlc;
using namespace mhdlc::infer;
using namespace mhdlc::test;

namespace {

constexpr std::string_view kModd =
    "parameter SETA = 8;\n"
    "parameter SETB = 9;\n"
    "modc #( A = 2 ) x0_modc ( x0_ + );\n"
    "modc #( SETA, SETB ) x1_modc ( x1_ + );\n"
    "modc #( A = SETA ) x2_modc ( x2_ +, .o1 (x2_o1[10:0]) );\n"
    "modc #( .A (2) ) x3_modc ( x3_ + );\n";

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

const Diagnostic* findCode(const std::vector<Diagnostic>& diagnostics,
                           std::string_view code) {
  for (const auto& diagnostic : diagnostics) {
    if (diagnostic.code == code)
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

const WidthExpr& signalWidth(const InferredModule& inferred, std::string_view name) {
  const InferredSignal* signal = inferred.findSignal(name);
  REQUIRE(signal);
  return signal->width;
}

const mhdlc::PortInfo* findPortInfo(const ResolvedInstance& instance,
                                    std::string_view name) {
  if (!instance.interface)
    return nullptr;
  for (const auto& port : instance.interface->ports) {
    if (port.name == name)
      return &port;
  }
  return nullptr;
}

} // namespace

TEST_CASE("instance parameter overrides determine net widths", "[infer][params]") {
  MetaHDLParser parser(kModd, "modd.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "modd", fixture.db());
  INFO(diagnosticSummary(inferred.diagnostics));

  // `modc #( A = 2 )` uses the module defaults for B and C.
  CHECK(signalWidth(inferred, "x0_i1").constantValue() == 2);
  CHECK(signalWidth(inferred, "x0_i2").constantValue() == 5);
  CHECK(signalWidth(inferred, "x0_o1").constantValue() == 7);

  // Positional overrides keep wrapper parameters symbolic.
  CHECK(signalWidth(inferred, "x1_i1").toString() == "SETA");
  CHECK(signalWidth(inferred, "x1_i2").toString() == "SETB");
  CHECK(signalWidth(inferred, "x1_o1").toString() == "SETA + SETB");

  // Named override of A only; the explicit slice keeps its own width.
  CHECK(signalWidth(inferred, "x2_i1").toString() == "SETA");
  CHECK(signalWidth(inferred, "x2_i2").constantValue() == 5);
  CHECK(signalWidth(inferred, "x2_o1").constantValue() == 11);

  // Standard SystemVerilog named override syntax.
  CHECK(signalWidth(inferred, "x3_i1").constantValue() == 2);

  REQUIRE(inferred.findSignal("x1_o1"));
  CHECK(inferred.findSignal("x1_o1")->widthExplicit == false);
  REQUIRE(inferred.findPort("x1_o1"));
  CHECK(inferred.findPort("x1_o1")->info.widthExpr == "SETA + SETB - 1:0");
  REQUIRE(inferred.findPort("x2_o1"));
  CHECK(inferred.findPort("x2_o1")->info.widthExpr == "10:0");
  CHECK_FALSE(hasCode(inferred.diagnostics, "mhdl::infer.instance-width-conflict"));
  // Widths that resolve through module parameters still fold; they are not
  // reported as unknown ports.
  CHECK_FALSE(hasCode(inferred.diagnostics, "mhdl::infer.unknown-port-width"));
}

TEST_CASE("instance port widths substitute overrides symbolically",
          "[infer][params]") {
  MetaHDLParser parser(kModd, "modd.mhdl");
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  ModuleIR ir = buildModuleIR(parser.module(), "modd", fixture.db());
  std::vector<Diagnostic> diagnostics;
  const std::vector<ResolvedInstance> instances =
      resolveInstances(ir, fixture.db(), diagnostics);
  INFO(diagnosticSummary(diagnostics));
  REQUIRE(instances.size() == 4);

  const ParamEnv parent = moduleParamEnv(ir);
  CHECK(parent.find("SETA"));
  CHECK(parent.find("SETA")->toString() == "SETA");

  const ParamEnv x0 =
      buildInstanceEnv(*instances[0].interface, *instances[0].instance, parent,
                       diagnostics);
  REQUIRE(x0.find("A"));
  CHECK(x0.find("A")->constantValue() == 2);
  REQUIRE(x0.find("B"));
  CHECK(x0.find("B")->constantValue() == 5);
  REQUIRE(x0.find("C"));
  CHECK(x0.find("C")->constantValue() == 7);

  const mhdlc::PortInfo* x0O1 = findPortInfo(instances[0], "o1");
  REQUIRE(x0O1);
  CHECK(instancePortWidth(*x0O1, x0).constantValue() == 7);

  const ParamEnv x1 =
      buildInstanceEnv(*instances[1].interface, *instances[1].instance, parent,
                       diagnostics);
  REQUIRE(x1.find("A"));
  CHECK(x1.find("A")->toString() == "SETA");
  REQUIRE(x1.find("C"));
  CHECK(x1.find("C")->toString() == "SETA + SETB");
  const mhdlc::PortInfo* x1O1 = findPortInfo(instances[1], "o1");
  REQUIRE(x1O1);
  CHECK(instancePortWidth(*x1O1, x1).toString() == "SETA + SETB");

  const ParamEnv x2 =
      buildInstanceEnv(*instances[2].interface, *instances[2].instance, parent,
                       diagnostics);
  REQUIRE(x2.find("A"));
  CHECK(x2.find("A")->toString() == "SETA");
  REQUIRE(x2.find("B"));
  CHECK(x2.find("B")->constantValue() == 5);
  REQUIRE(x2.find("C"));
  CHECK(x2.find("C")->toString() == "SETA + 5");
  const mhdlc::PortInfo* x2I2 = findPortInfo(instances[2], "i2");
  REQUIRE(x2I2);
  CHECK(instancePortWidth(*x2I2, x2).constantValue() == 5);
  const mhdlc::PortInfo* x2O1 = findPortInfo(instances[2], "o1");
  REQUIRE(x2O1);
  CHECK(instancePortWidth(*x2O1, x2).toString() == "SETA + 5");

  CHECK_FALSE(hasCode(diagnostics, "mhdl::infer.unknown-param"));
}

TEST_CASE("different instance overrides on one net conflict", "[infer][params]") {
  MetaHDLParser parser(
      "modc #( A = 2 ) ua ( shared_ + );\n"
      "modc #( A = 3 ) ub ( shared_ + );\n",
      "modd_conflict.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "modd", fixture.db());
  INFO(diagnosticSummary(inferred.diagnostics));

  CHECK(hasCode(inferred.diagnostics, "mhdl::infer.instance-width-conflict"));
  // The lattice only widens, so the wider instance wins.
  CHECK(signalWidth(inferred, "shared_i1").constantValue() == 3);
  CHECK(signalWidth(inferred, "shared_o1").constantValue() == 8);
}

TEST_CASE("unknown named parameter overrides are rejected", "[infer][params]") {
  MetaHDLParser parser("modc #( NOPE = 2 ) u ( u_ + );\n", "modd_bad.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "modd", fixture.db());
  CHECK(hasCode(inferred.diagnostics, "mhdl::infer.unknown-param"));
}

TEST_CASE("IB multi-dimensional packed ports carry their full width",
          "[infer][params][ib][mda]") {
  mhdlctest::TempTree tree({
      {"ip/mda_ip.sv",
       "module mda_ip (\n"
       "  input  logic [3:0][7:0] bus,\n"
       "  output logic [3:0][7:0] out\n"
       ");\n"
       "endmodule\n"},
  });
  const mhdlc::ModuleInterface iface =
      mhdlc::parseIbInterface((tree.root() / "ip/mda_ip.sv").string(), "mda_ip");
  REQUIRE(iface.ports.size() == 2);
  CHECK(iface.ports[0].widthExpr == "3:0][7:0");
  CHECK_FALSE(iface.ports[0].widthUnknown);

  const ParamEnv noOverrides;
  CHECK(instancePortWidth(iface.ports[0], noOverrides).constantValue() == 32);
  CHECK(instancePortWidth(iface.ports[1], noOverrides).constantValue() == 32);

  // The constraint reaches the connected nets: both become 32 bits instead of
  // the first packed dimension (4 bits).
  MetaHDLParser parser(
      "mda_ip u ( .bus(bus), .out(result) );\n"
      "assign bus = 32'd0;\n",
      "mda_top.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  fixture.db().add(iface);
  InferredModule inferred = inferModule(unit, "mda_top", fixture.db());
  INFO(diagnosticSummary(inferred.diagnostics));
  CHECK(signalWidth(inferred, "bus").constantValue() == 32);
  CHECK(signalWidth(inferred, "result").constantValue() == 32);
}

TEST_CASE("IB unresolved port types do not constrain net widths",
          "[infer][params][ib][failclosed]") {
  mhdlctest::TempTree tree({
      {"ip/struct_ip.sv",
       "module struct_ip (\n"
       "  input  pair_t din,\n"
       "  output logic  o\n"
       ");\n"
       "endmodule\n"},
  });
  const mhdlc::ModuleInterface iface =
      mhdlc::parseIbInterface((tree.root() / "ip/struct_ip.sv").string(),
                              "struct_ip");
  REQUIRE(iface.ports.size() == 2);
  CHECK(iface.ports[0].widthUnknown);
  CHECK(iface.ports[0].typeText == "pair_t");
  const ParamEnv noOverrides;
  CHECK(instancePortWidth(iface.ports[0], noOverrides).isUnknown());

  MetaHDLParser parser(
      "struct_ip u ( .din(din), .o(o) );\n"
      "assign din = 8'd0;\n",
      "struct_top.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  fixture.db().add(iface);
  InferredModule inferred = inferModule(unit, "struct_top", fixture.db());
  INFO(diagnosticSummary(inferred.diagnostics));

  // The unresolved port is reported instead of silently imposing 1 bit; other
  // width evidence (the assignment) determines the net.
  const Diagnostic* warning =
      findCode(inferred.diagnostics, "mhdl::infer.unknown-port-width");
  REQUIRE(warning);
  CHECK(warning->severity == Severity::Warning);
  CHECK(warning->message.find("struct_ip") != std::string::npos);
  CHECK(warning->message.find("din") != std::string::npos);
  CHECK(signalWidth(inferred, "din").constantValue() == 8);
}

TEST_CASE("package-scoped port widths do not leak into parent nets",
          "[infer][params][failclosed]") {
  InferFixture fixture;

  // A child whose port width is a package localparam: M1 cannot resolve it
  // (packages are only hoisted, not parsed into the parameter environment).
  MetaHDLParser childParser(
      "input [CW-1:0] a;\n"
      "output [CW-1:0] y;\n",
      "pkg_child.mhdl");
  REQUIRE_FALSE(childParser.hasErrors());
  InferredModule child = inferModule(childParser.module(), "pkg_child", fixture.db());
  REQUIRE(child.iface.ports.size() == 2);
  REQUIRE(child.iface.ports[0].widthExpr == "CW - 1:0");
  fixture.db().add(child.iface);

  // The symbolic width is not a width M1 can emit in the parent context.
  const ParamEnv noOverrides;
  CHECK(instancePortWidth(child.iface.ports[0], noOverrides).isUnknown());

  MetaHDLParser parentParser(
      "pkg_child u ( .a(bus), .y(out) );\n"
      "assign bus = 8'd0;\n"
      "assign out = 8'd0;\n",
      "pkg_top.mhdl");
  auto& unit = parentParser.module();
  INFO(parentParser.diagnosticSummary());
  REQUIRE_FALSE(parentParser.hasErrors());
  InferredModule inferred = inferModule(unit, "pkg_top", fixture.db());
  INFO(diagnosticSummary(inferred.diagnostics));

  // One warning per (module, port); the message names both.
  CHECK(countCode(inferred.diagnostics, "mhdl::infer.unknown-port-width") == 2);
  const Diagnostic* warning =
      findCode(inferred.diagnostics, "mhdl::infer.unknown-port-width");
  REQUIRE(warning);
  CHECK(warning->severity == Severity::Warning);
  CHECK(warning->message.find("pkg_child") != std::string::npos);
  CHECK(warning->message.find("M1 cannot determine") != std::string::npos);

  // Other width evidence determines the connected nets; no undeclared package
  // symbol reaches the parent's port text.
  CHECK(signalWidth(inferred, "bus").constantValue() == 8);
  CHECK(signalWidth(inferred, "out").constantValue() == 8);
  for (const auto& port : inferred.iface.ports) {
    INFO(port.name + ": " + port.widthExpr);
    CHECK(port.widthExpr.find("CW") == std::string::npos);
  }
}

TEST_CASE("unknown port widths warn once per module port",
          "[infer][params][failclosed]") {
  InferFixture fixture;
  mhdlc::ModuleInterface iface;
  iface.name = "pkg_multi";
  iface.ports = {
      {"a", PortDir::Input, "logic", "CW - 1:0", false, {}},
      {"y", PortDir::Output, "logic", "CW - 1:0", false, {}},
  };
  fixture.db().add(iface);

  // Two instances, so every port has two connections; deduplication keeps one
  // warning per (module, port).
  MetaHDLParser parser(
      "pkg_multi u1 ( .a(bus1), .y(out1) );\n"
      "pkg_multi u2 ( .a(bus2), .y(out2) );\n",
      "pkg_multi_top.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());
  InferredModule inferred = inferModule(unit, "pkg_multi_top", fixture.db());
  INFO(diagnosticSummary(inferred.diagnostics));

  CHECK(countCode(inferred.diagnostics, "mhdl::infer.unknown-port-width") == 2);
}

TEST_CASE("IB predefined integer ports constrain connected nets",
          "[infer][params][ib][width]") {
  mhdlctest::TempTree tree({
      {"ip/int_ip.sv",
       "module int_ip (\n"
       "  input  int    d,\n"
       "  input  byte   b,\n"
       "  input  logic [7:0] w,\n"
       "  output logic  o\n"
       ");\n"
       "endmodule\n"},
      {"ip/int_legacy_ip.sv",
       "module int_legacy_ip (d, i, o);\n"
       "  input integer d;\n"
       "  input int     i;\n"
       "  output logic  o;\n"
       "endmodule\n"},
  });
  const mhdlc::ModuleInterface iface =
      mhdlc::parseIbInterface((tree.root() / "ip/int_ip.sv").string(), "int_ip");
  REQUIRE(iface.ports.size() == 4);
  const ParamEnv noOverrides;
  CHECK(instancePortWidth(iface.ports[0], noOverrides).constantValue() == 32);
  CHECK(instancePortWidth(iface.ports[1], noOverrides).constantValue() == 8);
  CHECK(instancePortWidth(iface.ports[2], noOverrides).constantValue() == 8);
  CHECK(instancePortWidth(iface.ports[3], noOverrides).constantValue() == 1);

  const mhdlc::ModuleInterface legacy = mhdlc::parseIbInterface(
      (tree.root() / "ip/int_legacy_ip.sv").string(), "int_legacy_ip");
  REQUIRE(legacy.ports.size() == 3);
  CHECK(instancePortWidth(legacy.ports[0], noOverrides).constantValue() == 32);
  CHECK(instancePortWidth(legacy.ports[1], noOverrides).constantValue() == 32);

  MetaHDLParser parser(
      "int_ip u ( .d(d), .b(b), .w(w), .o(o) );\n"
      "int_legacy_ip ul ( .d(di), .i(ii), .o(oi) );\n",
      "int_top.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());
  InferFixture fixture;
  fixture.db().add(iface);
  fixture.db().add(legacy);
  InferredModule inferred = inferModule(unit, "int_top", fixture.db());
  INFO(diagnosticSummary(inferred.diagnostics));

  CHECK(signalWidth(inferred, "d").constantValue() == 32);
  CHECK(signalWidth(inferred, "b").constantValue() == 8);
  CHECK(signalWidth(inferred, "w").constantValue() == 8);
  CHECK(signalWidth(inferred, "o").constantValue() == 1);
  CHECK(signalWidth(inferred, "di").constantValue() == 32);
  CHECK(signalWidth(inferred, "ii").constantValue() == 32);
  CHECK(signalWidth(inferred, "oi").constantValue() == 1);
  CHECK_FALSE(hasCode(inferred.diagnostics, "mhdl::infer.unknown-port-width"));
}

TEST_CASE("IB parameter defaults that cannot fold warn instead of staying silent",
          "[infer][params][ib][failclosed]") {
  mhdlctest::TempTree tree({
      {"ip/fn_ip.sv",
       "module fn_ip #(parameter W = F(4)) (\n"
       "  input  logic [W-1:0] d,\n"
       "  output logic         o\n"
       ");\n"
       "endmodule\n"},
  });
  const mhdlc::ModuleInterface iface =
      mhdlc::parseIbInterface((tree.root() / "ip/fn_ip.sv").string(), "fn_ip");
  REQUIRE(iface.ports.size() == 2);
  const ParamEnv noOverrides;
  CHECK(instancePortWidth(iface.ports[0], noOverrides).isUnknown());

  MetaHDLParser parser(
      "fn_ip u ( .d(din), .o(o) );\n"
      "assign din = 8'd0;\n",
      "fn_top.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());
  InferFixture fixture;
  fixture.db().add(iface);
  InferredModule inferred = inferModule(unit, "fn_top", fixture.db());
  INFO(diagnosticSummary(inferred.diagnostics));

  // Previously the unknown width was dropped without a diagnostic; now the
  // connection adds no constraint and the port is reported.
  const Diagnostic* warning =
      findCode(inferred.diagnostics, "mhdl::infer.unknown-port-width");
  REQUIRE(warning);
  CHECK(warning->severity == Severity::Warning);
  CHECK(warning->message.find("fn_ip") != std::string::npos);
  CHECK(warning->message.find("d") != std::string::npos);
  CHECK(signalWidth(inferred, "din").constantValue() == 8);
}
