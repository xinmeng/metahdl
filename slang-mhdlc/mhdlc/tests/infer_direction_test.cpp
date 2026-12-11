#include <catch2/catch_test_macros.hpp>

#include <string>
#include <string_view>
#include <vector>

#include "infer_test_util.hh"
#include "mhdlc/infer/infer.hh"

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

size_t countCode(const std::vector<Diagnostic>& diagnostics, std::string_view code) {
  size_t result = 0;
  for (const auto& diagnostic : diagnostics) {
    if (diagnostic.code == code)
      result++;
  }
  return result;
}

PortDir directionOf(const InferredModule& module, std::string_view name) {
  const InferredSignal* signal = module.findSignal(name);
  REQUIRE(signal);
  return signal->direction;
}

} // namespace

TEST_CASE("infer directions from continuous assignments", "[infer][direction]") {
  MetaHDLParser parser(
      "assign a = b;\n"
      "assign c = c + 1'b1;\n"
      "assign d = e;\n"
      "assign f = e;\n",
      "directions_assign.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "assigns", fixture.db());

  CHECK(directionOf(inferred, "b") == PortDir::Input);
  CHECK(directionOf(inferred, "a") == PortDir::Output);
  CHECK(directionOf(inferred, "c") == PortDir::NonPort);
  CHECK(directionOf(inferred, "e") == PortDir::Input);
  CHECK(directionOf(inferred, "d") == PortDir::Output);
  CHECK(directionOf(inferred, "f") == PortDir::Output);

  REQUIRE(inferred.findPort("a"));
  REQUIRE(inferred.findPort("b"));
  CHECK(inferred.findPort("c") == nullptr);
  // Ports are sorted by name.
  std::vector<std::string> names;
  for (const auto& port : inferred.ports)
    names.push_back(port.name);
  CHECK(names == std::vector<std::string>{"a", "b", "d", "e", "f"});
  CHECK(inferred.iface.ports.size() == names.size());
}

TEST_CASE("infer directions from procedural blocks and locals", "[infer][direction]") {
  MetaHDLParser parser(
      "input i;\n"
      "output o;\n"
      "always_comb begin\n"
      "  logic tmp;\n"
      "  tmp = i;\n"
      "  o = tmp;\n"
      "end\n",
      "directions_always.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "always", fixture.db());

  CHECK(directionOf(inferred, "i") == PortDir::Input);
  CHECK(directionOf(inferred, "o") == PortDir::Output);
  CHECK(inferred.findSignal("tmp") == nullptr);
  CHECK(inferred.findPort("tmp") == nullptr);
}

TEST_CASE("infer directions from ff blocks", "[infer][direction]") {
  MetaHDLParser parser(
      "ff clk, rst_n;\n"
      "  q_ff, d;\n"
      "  r_ff, d, 1'b0;\n"
      "endff\n",
      "directions_ff.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "ff", fixture.db());

  CHECK(directionOf(inferred, "clk") == PortDir::Input);
  CHECK(directionOf(inferred, "rst_n") == PortDir::Input);
  CHECK(directionOf(inferred, "d") == PortDir::Input);
  CHECK(directionOf(inferred, "q_ff") == PortDir::Output);
  CHECK(directionOf(inferred, "r_ff") == PortDir::Output);
}

TEST_CASE("infer directions from fsm blocks", "[infer][direction]") {
  MetaHDLParser parser(
      "fsm f, clk, rst_n;\n"
      "IDLE: begin\n"
      "  busy = 1'b1;\n"
      "  if (req) goto RUN;\n"
      "end\n"
      "RUN: begin\n"
      "  busy = 1'b0;\n"
      "  goto IDLE;\n"
      "end\n"
      "endfsm\n",
      "directions_fsm.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "fsm", fixture.db());

  CHECK(directionOf(inferred, "clk") == PortDir::Input);
  CHECK(directionOf(inferred, "rst_n") == PortDir::Input);
  CHECK(directionOf(inferred, "req") == PortDir::Input);
  CHECK(directionOf(inferred, "busy") == PortDir::Output);
  // The FSM name and state labels never become signals.
  CHECK(inferred.findSignal("f") == nullptr);
  CHECK(inferred.findSignal("IDLE") == nullptr);
  CHECK(inferred.findSignal("RUN") == nullptr);
}

TEST_CASE("infer directions from instance connections", "[infer][direction][instance]") {
  MetaHDLParser parser(
      "infer_ip u (.i(a), .d(d), .o(o), .io(io));\n",
      "directions_inst.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  REQUIRE(fixture.db().find("infer_ip") != nullptr);
  InferredModule inferred = inferModule(unit, "inst", fixture.db());

  CHECK(directionOf(inferred, "a") == PortDir::Input);
  CHECK(directionOf(inferred, "d") == PortDir::Input);
  CHECK(directionOf(inferred, "o") == PortDir::Output);
  // The instance inout drives and loads the net.
  CHECK(directionOf(inferred, "io") == PortDir::NonPort);
}

TEST_CASE("numeric and empty regex results keep their connection meaning",
          "[infer][direction][instance]") {
  // Legacy mhdlc turns a numeric regex rewrite into a constant connection and
  // drops an empty rewrite. W3 must preserve both meanings instead of
  // reporting both as unconnected, but it must not invent nets for either.
  MetaHDLParser parser("moda u ( \"s/i1/1'b0/g\", \"s/i2//g\" );\n",
                       "directions_inst_regex.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "inst_regex", fixture.db());
  std::string summary;
  for (const auto& diagnostic : inferred.diagnostics)
    summary += diagnostic.code + std::string(" ");
  INFO(summary);

  REQUIRE(inferred.instances.size() == 1);
  const InstanceConnection* constant = nullptr;
  const InstanceConnection* empty = nullptr;
  for (const auto& connection : inferred.instances[0].connections) {
    if (connection.portName == "i1")
      constant = &connection;
    if (connection.portName == "i2")
      empty = &connection;
  }
  REQUIRE(constant);
  REQUIRE(empty);
  // A numeric rewrite is a literal connection: no net, not unconnected.
  CHECK_FALSE(constant->unconnected);
  CHECK(constant->netName.empty());
  CHECK(constant->constantText == "1'b0");
  // An empty rewrite stays unconnected.
  CHECK(empty->unconnected);
  CHECK(empty->constantText.empty());

  // Neither rewritten port becomes an inferred signal.
  CHECK(inferred.findSignal("i1") == nullptr);
  CHECK(inferred.findSignal("i2") == nullptr);
  CHECK(inferred.findSignal("o1") != nullptr);
}

TEST_CASE("an explicit connection after a regex rule keeps its net and sink",
          "[infer][direction][instance]") {
  // Rules rewrite the defaults; `.i1(a)` replaces the constant produced by the
  // rule, so `a` must be loaded by the instance input port.
  MetaHDLParser parser("moda u ( \"s/i1/1'b0/g\", .i1(a) );\n",
                       "directions_inst_explicit_after_rule.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred =
      inferModule(unit, "inst_explicit_after_rule", fixture.db());
  std::string summary;
  for (const auto& diagnostic : inferred.diagnostics)
    summary += diagnostic.code + std::string(" ");
  INFO(summary);

  REQUIRE(inferred.instances.size() == 1);
  const InstanceConnection* i1 = nullptr;
  for (const auto& connection : inferred.instances[0].connections) {
    if (connection.portName == "i1")
      i1 = &connection;
  }
  REQUIRE(i1);
  CHECK_FALSE(i1->unconnected);
  CHECK(i1->netName == "a");
  CHECK(i1->constantText.empty());

  REQUIRE(inferred.findSignal("a"));
  CHECK(inferred.findSignal("a")->direction == PortDir::Input);
  CHECK(inferred.findSignal("a")->sinks.size() == 1);
}

TEST_CASE("bare module-name declarations default-connect every port",
          "[infer][direction][instance]") {
  MetaHDLParser parser("moda u;\n", "directions_default.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "defaults", fixture.db());

  CHECK(directionOf(inferred, "i1") == PortDir::Input);
  CHECK(directionOf(inferred, "i2") == PortDir::Input);
  CHECK(directionOf(inferred, "o1") == PortDir::Output);
}

TEST_CASE("explicit directions override inference and nonport is internal",
          "[infer][direction]") {
  MetaHDLParser parser(
      "input x;\n"
      "output y;\n"
      "nonport n;\n"
      "assign x = y;\n"
      "assign n = x;\n"
      "assign y = n;\n",
      "directions_explicit.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "explicit", fixture.db());

  CHECK(directionOf(inferred, "x") == PortDir::Input);
  CHECK(directionOf(inferred, "y") == PortDir::Output);
  CHECK(directionOf(inferred, "n") == PortDir::NonPort);
  REQUIRE(inferred.findSignal("x"));
  CHECK(inferred.findSignal("x")->explicitDirection);
  REQUIRE(inferred.findSignal("n"));
  CHECK(inferred.findSignal("n")->explicitDirection);
  // Without portchk an explicit direction never errors on conflicting usage.
  CHECK_FALSE(hasCode(inferred.diagnostics, "mhdl::infer.portchk"));
}

TEST_CASE("nonport nets widen with their drivers", "[infer][direction]") {
  MetaHDLParser parser(
      "nonport cnt;\n"
      "assign cnt = cnt + 1;\n"
      "assign o = cnt;\n",
      "directions_nonport_widen.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "nonport_widen", fixture.db());

  CHECK(directionOf(inferred, "cnt") == PortDir::NonPort);
  REQUIRE(inferred.findSignal("cnt"));
  // The unsized `+ 1` expression widens the internal net; it is not pinned to
  // 1 bit and does not raise a width conflict.
  CHECK(inferred.findSignal("cnt")->width.constantValue() == 32);
  CHECK_FALSE(inferred.findSignal("cnt")->widthExplicit);
  CHECK_FALSE(hasCode(inferred.diagnostics, "mhdl::infer.width-conflict"));
  CHECK_FALSE(hasErrors(inferred.diagnostics));
  REQUIRE(inferred.findSignal("o"));
  CHECK(inferred.findSignal("o")->width.constantValue() == 32);
}

TEST_CASE("portchk reports driven inputs and new ports", "[infer][direction][portchk]") {
  MetaHDLParser conflict(
      "metahdl + portchk;\n"
      "input x;\n"
      "output y;\n"
      "assign x = y;\n"
      "assign y = x;\n",
      "portchk_conflict.mhdl");
  auto& conflictUnit = conflict.module();
  INFO(conflict.diagnosticSummary());
  REQUIRE_FALSE(conflict.hasErrors());
  InferFixture conflictFixture;
  InferredModule conflictModule =
      inferModule(conflictUnit, "conflict", conflictFixture.db());
  CHECK(conflictModule.portCheck);
  CHECK(hasCode(conflictModule.diagnostics, "mhdl::infer.portchk"));
  bool sawDrivenInput = false;
  for (const auto& diagnostic : conflictModule.diagnostics) {
    if (diagnostic.code == "mhdl::infer.portchk" &&
        diagnostic.message.find("declared input but is driven") != std::string::npos)
      sawDrivenInput = true;
  }
  CHECK(sawDrivenInput);

  MetaHDLParser extra(
      "metahdl + portchk;\n"
      "assign extra = i;\n",
      "portchk_extra.mhdl");
  auto& extraUnit = extra.module();
  INFO(extra.diagnosticSummary());
  REQUIRE_FALSE(extra.hasErrors());
  InferFixture extraFixture;
  InferredModule extraModule = inferModule(extraUnit, "extra", extraFixture.db());
  CHECK(countCode(extraModule.diagnostics, "mhdl::infer.portchk") == 2);

  // `metahdl - portchk;` turns the check back off.
  MetaHDLParser disabled(
      "metahdl + portchk;\n"
      "metahdl - portchk;\n"
      "input x;\n"
      "assign x = x;\n",
      "portchk_disabled.mhdl");
  auto& disabledUnit = disabled.module();
  INFO(disabled.diagnosticSummary());
  REQUIRE_FALSE(disabled.hasErrors());
  InferFixture disabledFixture;
  InferredModule disabledModule =
      inferModule(disabledUnit, "disabled", disabledFixture.db());
  CHECK_FALSE(disabledModule.portCheck);
  CHECK_FALSE(hasCode(disabledModule.diagnostics, "mhdl::infer.portchk"));
}

TEST_CASE("portchk reports missing output drivers", "[infer][direction][portchk]") {
  MetaHDLParser parser(
      "metahdl + portchk;\n"
      "output y;\n",
      "portchk_missing.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "missing", fixture.db());
  bool sawMissing = false;
  for (const auto& diagnostic : inferred.diagnostics) {
    if (diagnostic.code == "mhdl::infer.portchk" &&
        diagnostic.message.find("missing output") != std::string::npos)
      sawMissing = true;
  }
  CHECK(sawMissing);
}

TEST_CASE("inference lints multi-driver nets and unused outputs", "[infer][direction][lint]") {
  MetaHDLParser multi(
      "assign x = a;\n"
      "assign x = b;\n",
      "lint_multi.mhdl");
  auto& multiUnit = multi.module();
  INFO(multi.diagnosticSummary());
  REQUIRE_FALSE(multi.hasErrors());
  InferFixture multiFixture;
  InferredModule multiModule = inferModule(multiUnit, "multi", multiFixture.db());
  CHECK(hasCode(multiModule.diagnostics, "mhdl::infer.multi-driver"));

  MetaHDLParser unused("output lonely;\n", "lint_unused.mhdl");
  auto& unusedUnit = unused.module();
  INFO(unused.diagnosticSummary());
  REQUIRE_FALSE(unused.hasErrors());
  InferFixture unusedFixture;
  InferredModule unusedModule = inferModule(unusedUnit, "unused", unusedFixture.db());
  CHECK(hasCode(unusedModule.diagnostics, "mhdl::infer.unused-output"));
  CHECK_FALSE(hasCode(unusedModule.diagnostics, "mhdl::infer.unused-signal"));
}

TEST_CASE("an explicitly declared but entirely unused signal is an error",
          "[infer][direction]") {
  MetaHDLParser parser("logic unused;\n", "unused_signal.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "unused_signal", fixture.db());
  CHECK(hasCode(inferred.diagnostics, "mhdl::infer.unused-signal"));
}

TEST_CASE("unknown instantiated modules produce a warning", "[infer][direction][instance]") {
  MetaHDLParser parser("unknown_mod u (.x(a));\n", "unknown_module.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "unknown", fixture.db());
  CHECK(hasCode(inferred.diagnostics, "mhdl::infer.unknown-module"));
  CHECK(inferred.findSignal("a") == nullptr);
}

TEST_CASE("function bodies contribute reads to the net graph",
          "[infer][direction][subroutine]") {
  MetaHDLParser parser(
      "logic [7:0] seed;\n"
      "function logic [7:0] add_seed(input logic [7:0] value);\n"
      "  logic local_tmp;\n"
      "  local_tmp = value[0];\n"
      "  add_seed = value + seed + local_tmp;\n"
      "endfunction\n"
      "assign o = add_seed(8'h1);\n",
      "directions_function_read.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "function_read", fixture.db());

  // `seed` is only read inside the function body; it must still be a load.
  CHECK(directionOf(inferred, "seed") == PortDir::Input);
  CHECK(directionOf(inferred, "o") == PortDir::Output);
  // Function locals, ports and the return variable never become signals.
  CHECK(inferred.findSignal("local_tmp") == nullptr);
  CHECK(inferred.findSignal("value") == nullptr);
  CHECK(inferred.findSignal("add_seed") == nullptr);
  CHECK_FALSE(hasCode(inferred.diagnostics, "mhdl::infer.unused-signal"));
}

TEST_CASE("implicit nets read only inside a function keep Phase B widths",
          "[infer][direction][subroutine][oracle]") {
  MetaHDLParser parser(
      "function logic [7:0] masked(input logic [7:0] value);\n"
      "  masked = value & gate;\n"
      "endfunction\n"
      "assign o = masked(i);\n",
      "directions_function_implicit.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "function_implicit", fixture.db());

  // Without the function body read, `gate` has no tentative declaration and
  // the oracle module fails to elaborate, losing every Phase B width.
  REQUIRE(inferred.findSignal("gate"));
  CHECK(inferred.findSignal("gate")->direction == PortDir::Input);
  CHECK_FALSE(hasCode(inferred.diagnostics, "mhdl::infer.oracle-failed"));
  CHECK_FALSE(inferred.stats.oracleFailed);
  CHECK(inferred.stats.usedOracle);
}

TEST_CASE("task bodies contribute drivers to the net graph",
          "[infer][direction][subroutine]") {
  MetaHDLParser parser(
      "output o;\n"
      "task drive_o;\n"
      "  logic tmp;\n"
      "  tmp = 1'b1;\n"
      "  o = tmp;\n"
      "endtask\n"
      "always_comb begin\n"
      "  drive_o();\n"
      "end\n",
      "directions_task_write.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "task_write", fixture.db());

  REQUIRE(inferred.findSignal("o"));
  CHECK(inferred.findSignal("o")->direction == PortDir::Output);
  // The write in the task body is a driver.
  CHECK_FALSE(inferred.findSignal("o")->drivers.empty());
  CHECK(inferred.findSignal("tmp") == nullptr);
  CHECK(inferred.findSignal("drive_o") == nullptr);
}

TEST_CASE("bare ff blocks load the default clock and reset",
          "[infer][direction][ff]") {
  MetaHDLParser parser(
      "ff;\n"
      "  q, d;\n"
      "endff\n",
      "directions_ff_default.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "ff_default", fixture.db());

  CHECK(directionOf(inferred, "clock") == PortDir::Input);
  CHECK(directionOf(inferred, "reset_n") == PortDir::Input);
  CHECK(directionOf(inferred, "d") == PortDir::Input);
  CHECK(directionOf(inferred, "q") == PortDir::Output);
  CHECK(inferred.findSignal("clk") == nullptr);
  CHECK(inferred.findSignal("rst_n") == nullptr);
}

TEST_CASE("clock and reset control variables apply from their source position",
          "[infer][direction][ff]") {
  MetaHDLParser parser(
      "ff;\n"
      "  q0, d0;\n"
      "endff\n"
      "metahdl clock = clk_a;\n"
      "metahdl reset = rst_a;\n"
      "ff;\n"
      "  q1, d1;\n"
      "endff\n"
      "metahdl clock = clk_b;\n"
      "ff;\n"
      "  q2, d2;\n"
      "endff\n",
      "directions_ff_evar.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "ff_evar", fixture.db());

  // The first block precedes every assignment, so the defaults apply.
  CHECK(directionOf(inferred, "clock") == PortDir::Input);
  CHECK(directionOf(inferred, "reset_n") == PortDir::Input);
  // Assignments before a block change its effective clock/reset.
  CHECK(directionOf(inferred, "clk_a") == PortDir::Input);
  CHECK(directionOf(inferred, "rst_a") == PortDir::Input);
  // A later clock assignment does not retroactively change earlier blocks.
  CHECK(directionOf(inferred, "clk_b") == PortDir::Input);
  // `reset` still carries the rst_a value from before the second block, so
  // both later blocks load it.
  REQUIRE(inferred.findSignal("rst_a"));
  CHECK(inferred.findSignal("rst_a")->sinks.size() == 2);
  CHECK(inferred.findSignal("rst_b") == nullptr);
}

TEST_CASE("bare fsm blocks load the default clock and reset",
          "[infer][direction][fsm]") {
  MetaHDLParser parser(
      "fsm f;\n"
      "IDLE: begin\n"
      "  busy = 1'b1;\n"
      "  goto RUN;\n"
      "end\n"
      "RUN: begin\n"
      "  busy = 1'b0;\n"
      "  goto IDLE;\n"
      "end\n"
      "endfsm\n",
      "directions_fsm_default.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "fsm_default", fixture.db());

  CHECK(directionOf(inferred, "clock") == PortDir::Input);
  CHECK(directionOf(inferred, "reset_n") == PortDir::Input);
  CHECK(directionOf(inferred, "busy") == PortDir::Output);
}

TEST_CASE("inferred PortInfo keeps type text and width range separate",
          "[infer][direction][port]") {
  MetaHDLParser parser(
      "typedef logic [7:0] byte_t;\n"
      "input logic [7:0] i;\n"
      "input [3:0] raw;\n"
      "input byte_t named;\n"
      "output logic [7:0] o;\n"
      "assign o = i + raw;\n"
      "assign o2 = named;\n",
      "directions_port_info.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "port_info", fixture.db());

  // Keyword types keep only the keyword; the packed range is in widthExpr.
  REQUIRE(inferred.findPort("i"));
  CHECK(inferred.findPort("i")->info.typeText == "logic");
  CHECK(inferred.findPort("i")->info.widthExpr == "7:0");
  REQUIRE(inferred.findPort("o"));
  CHECK(inferred.findPort("o")->info.typeText == "logic");
  CHECK(inferred.findPort("o")->info.widthExpr == "7:0");

  // An implicit type has no type text; the range stays in widthExpr.
  REQUIRE(inferred.findPort("raw"));
  CHECK(inferred.findPort("raw")->info.typeText.empty());
  CHECK(inferred.findPort("raw")->info.widthExpr == "3:0");

  // A named type keeps its base name.
  REQUIRE(inferred.findPort("named"));
  CHECK(inferred.findPort("named")->info.typeText == "byte_t");

  // W4 can print typeText and widthExpr together without repeating a range.
  for (const auto& port : inferred.iface.ports) {
    CHECK(port.typeText.find('[') == std::string::npos);
    CHECK(port.typeText.find(']') == std::string::npos);
    CHECK(port.widthExpr.find('[') == std::string::npos);
    CHECK(port.widthExpr.find(']') == std::string::npos);
  }
}
