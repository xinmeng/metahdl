#include <catch2/catch_test_macros.hpp>

#include <string>
#include <string_view>
#include <vector>

#include "infer_test_util.hh"
#include "mhdlc/infer/infer.hh"
#include "mhdlc/infer/net_graph.hh"
#include "mhdlc/infer/params.hh"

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
  CHECK_FALSE(hasCode(inferred.diagnostics, "mhdlc::infer.instance-width-conflict"));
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

  CHECK_FALSE(hasCode(diagnostics, "mhdlc::infer.unknown-param"));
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

  CHECK(hasCode(inferred.diagnostics, "mhdlc::infer.instance-width-conflict"));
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
  CHECK(hasCode(inferred.diagnostics, "mhdlc::infer.unknown-param"));
}
