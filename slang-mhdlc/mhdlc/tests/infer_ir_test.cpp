#include <catch2/catch_test_macros.hpp>

#include "infer_test_util.hh"
#include "mhdlc/infer/infer.hh"
#include "mhdlc/infer/ir.hh"

using namespace mhdlc;
using namespace mhdlc::infer;
using namespace mhdlc::test;
using namespace slang::syntax;

TEST_CASE("infer IR classifies block locals separately from module signals",
          "[infer][ir]") {
  MetaHDLParser parser(
      "input i;\n"
      "output o;\n"
      "always_comb begin\n"
      "  logic tmp;\n"
      "  tmp = i;\n"
      "  o = tmp;\n"
      "end\n",
      "ir_local.mhdl");
  auto& module = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  ModuleIR ir = buildModuleIR(module, "tiny", fixture.db());
  REQUIRE(ir.name == "tiny");
  REQUIRE(ir.decls.size() == 2);
  REQUIRE(ir.blocks.size() == 1);
  REQUIRE(ir.blocks[0].kind == BlockIR::Kind::Always);
  REQUIRE(ir.blocks[0].scope);

  const Scope& blockScope = *ir.blocks[0].scope;
  CHECK(ir.resolveName("tmp", blockScope) == NameClass::Local);
  CHECK(ir.resolveName("i", blockScope) == NameClass::ModuleSignal);
  CHECK(ir.resolveName("o", blockScope) == NameClass::ModuleSignal);
  CHECK(blockScope.localNames() == std::vector<std::string>{"tmp"});

  // At module scope the local is not visible.
  CHECK(ir.resolveName("tmp", *ir.moduleScope) == NameClass::Unknown);
  CHECK(ir.moduleScope->signalNames() == std::vector<std::string>{"i", "o"});

  REQUIRE(ir.findDecl("i"));
  CHECK(ir.findDecl("i")->isPort);
  CHECK(ir.findDecl("i")->hasExplicitDirection);
  CHECK(ir.findDecl("i")->direction == PortDir::Input);
  REQUIRE(ir.findDecl("o"));
  CHECK(ir.findDecl("o")->direction == PortDir::Output);
  CHECK(ir.findDecl("tmp") == nullptr);
}

TEST_CASE("infer IR resolves parameters, nonports and unknown names", "[infer][ir]") {
  MetaHDLParser parser(
      "parameter W = 8;\n"
      "nonport n;\n"
      "input [W-1:0] i;\n"
      "logic internal;\n"
      "assign internal = i;\n",
      "ir_names.mhdl");
  auto& module = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  ModuleIR ir = buildModuleIR(module, "names", fixture.db());
  REQUIRE(ir.params.size() == 1);
  CHECK(ir.params[0].name == "W");
  REQUIRE(ir.findParam("W"));
  REQUIRE(ir.findParam("W")->defaultValue);

  const Scope& root = *ir.moduleScope;
  CHECK(ir.resolveName("W", root) == NameClass::Param);
  CHECK(ir.resolveName("n", root) == NameClass::ModuleSignal);
  CHECK(ir.resolveName("internal", root) == NameClass::ModuleSignal);
  CHECK(ir.resolveName("missing", root) == NameClass::Unknown);

  REQUIRE(ir.findDecl("n"));
  CHECK(ir.findDecl("n")->kind == DeclIR::Kind::NonPort);
  CHECK(ir.findDecl("n")->direction == PortDir::NonPort);
  CHECK(ir.findDecl("n")->hasExplicitDirection);
}

TEST_CASE("infer IR treats for loop variables and function locals as local",
          "[infer][ir]") {
  MetaHDLParser parser(
      "input clk;\n"
      "logic [7:0] acc;\n"
      "function logic [7:0] inc(input logic [7:0] value);\n"
      "  logic local_tmp;\n"
      "  local_tmp = value[0];\n"
      "  inc = value + local_tmp;\n"
      "endfunction\n"
      "always_ff @(posedge clk) begin\n"
      "  for (int idx = 0; idx < 8; idx++) begin\n"
      "    acc[idx] <= inc(acc);\n"
      "  end\n"
      "end\n",
      "ir_scopes.mhdl");
  auto& module = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  ModuleIR ir = buildModuleIR(module, "scopes", fixture.db());

  REQUIRE(ir.subroutines.size() == 1);
  CHECK(ir.subroutines[0].kind == SubroutineIR::Kind::Function);
  CHECK(ir.subroutines[0].name == "inc");
  REQUIRE(ir.subroutines[0].scope);
  CHECK(ir.resolveName("local_tmp", *ir.subroutines[0].scope) == NameClass::Local);
  CHECK(ir.resolveName("value", *ir.subroutines[0].scope) == NameClass::Local);
  // The function name is the return variable, never a module signal.
  CHECK(ir.resolveName("inc", *ir.subroutines[0].scope) == NameClass::Local);
  // Module signals are still visible from the subroutine body.
  CHECK(ir.resolveName("acc", *ir.subroutines[0].scope) == NameClass::ModuleSignal);

  REQUIRE(ir.blocks.size() == 1);
  REQUIRE(ir.blocks[0].scope);
  // The loop variable is only visible inside the for loop. The IR stores the
  // always-block scope, where idx is not declared directly.
  CHECK(ir.resolveName("idx", *ir.blocks[0].scope) == NameClass::Unknown);
}

TEST_CASE("infer IR resolves a bare module-name declaration as an instance",
          "[infer][ir][instance]") {
  MetaHDLParser parser("moda u;\n", "ir_inst.mhdl");
  auto& module = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  REQUIRE(fixture.db().find("moda") != nullptr);
  ModuleIR ir = buildModuleIR(module, "inst", fixture.db());

  REQUIRE(ir.instances.size() == 1);
  CHECK(ir.instances[0].moduleName == "moda");
  CHECK(ir.instances[0].instanceName == "u");
  CHECK(ir.instances[0].declaration != nullptr);
  CHECK(ir.instances[0].syntax == nullptr);
  // The declaration became an instance, not a signal.
  CHECK(ir.findDecl("u") == nullptr);
}

TEST_CASE("infer IR keeps typedef-typed declarations as declarations",
          "[infer][ir][instance]") {
  MetaHDLParser parser(
      "typedef struct packed { logic [3:0] a; } pair_t;\n"
      "pair_t p;\n",
      "ir_typedef.mhdl");
  auto& module = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  ModuleIR ir = buildModuleIR(module, "typedefs", fixture.db());
  CHECK(ir.instances.empty());
  REQUIRE(ir.findDecl("p"));
  CHECK(ir.findDecl("p")->kind == DeclIR::Kind::Data);
}

TEST_CASE("generate regions reject nested MetaHDL constructs",
          "[infer][ir][generate]") {
  {
    MetaHDLParser parser(
        "input clk;\n"
        "input rst_n;\n"
        "output q;\n"
        "generate\n"
        "  if (1) begin : g\n"
        "    ff clk, rst_n;\n"
        "      q, 1'b1, 1'b0;\n"
        "    endff\n"
        "  end\n"
        "endgenerate\n",
        "generate_ff.mhdl");
    auto& module = parser.module();
    INFO(parser.diagnosticSummary());
    REQUIRE_FALSE(parser.hasErrors());

    InferFixture fixture;
    const std::vector<Diagnostic> diagnostics =
        collectGenerateDiagnostics(module, fixture.db());
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics[0].code == "mhdl::infer.generate-unsupported");
    CHECK(diagnostics[0].severity == Severity::Error);
    CHECK(diagnostics[0].message.find("ff") != std::string::npos);
  }

  {
    // The `moda u;` fallback is a declaration until ModuleIR resolves it; the
    // generate walker must apply the same instance test.
    MetaHDLParser parser(
        "input i;\n"
        "output o;\n"
        "generate\n"
        "  if (1) begin : g\n"
        "    moda u;\n"
        "  end\n"
        "endgenerate\n",
        "generate_instance.mhdl");
    auto& module = parser.module();
    REQUIRE_FALSE(parser.hasErrors());

    InferFixture fixture;
    REQUIRE(fixture.db().find("moda") != nullptr);
    const std::vector<Diagnostic> diagnostics =
        collectGenerateDiagnostics(module, fixture.db());
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics[0].code == "mhdl::infer.generate-unsupported");

    // inferModule appends the same diagnostics so the driver aborts.
    InferredModule inferred = inferModule(module, "gen_inst", fixture.db());
    CHECK(hasErrors(inferred.diagnostics));
  }

  {
    // Plain SystemVerilog generate bodies stay pass-through.
    MetaHDLParser parser(
        "input i;\n"
        "output o;\n"
        "generate\n"
        "  if (1) begin : g\n"
        "    assign o = i;\n"
        "  end\n"
        "endgenerate\n",
        "generate_ok.mhdl");
    auto& module = parser.module();
    REQUIRE_FALSE(parser.hasErrors());

    InferFixture fixture;
    CHECK(collectGenerateDiagnostics(module, fixture.db()).empty());
  }

  {
    // A bare conditional generate construct (no generate/endgenerate) is a
    // module member of a different kind; it must be walked the same way.
    MetaHDLParser parser(
        "input clk;\n"
        "input rst_n;\n"
        "output q;\n"
        "if (1) begin : g\n"
        "  ff clk, rst_n;\n"
        "    q, 1'b1, 1'b0;\n"
        "  endff\n"
        "end\n",
        "bare_if_ff.mhdl");
    auto& module = parser.module();
    INFO(parser.diagnosticSummary());
    REQUIRE_FALSE(parser.hasErrors());

    InferFixture fixture;
    const std::vector<Diagnostic> diagnostics =
        collectGenerateDiagnostics(module, fixture.db());
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics[0].code == "mhdl::infer.generate-unsupported");
    CHECK(diagnostics[0].severity == Severity::Error);
    CHECK(diagnostics[0].message.find("ff") != std::string::npos);
  }

  {
    // Bare loop generate containing the `moda u;` instance spelling.
    MetaHDLParser parser(
        "input i;\n"
        "output o;\n"
        "for (genvar k = 0; k < 2; k++) begin : g\n"
        "  moda u;\n"
        "end\n",
        "bare_for_inst.mhdl");
    auto& module = parser.module();
    INFO(parser.diagnosticSummary());
    REQUIRE_FALSE(parser.hasErrors());

    InferFixture fixture;
    REQUIRE(fixture.db().find("moda") != nullptr);
    const std::vector<Diagnostic> diagnostics =
        collectGenerateDiagnostics(module, fixture.db());
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics[0].code == "mhdl::infer.generate-unsupported");
  }

  {
    // Bare case generate is walked too.
    MetaHDLParser parser(
        "input clk;\n"
        "input rst_n;\n"
        "output q;\n"
        "case (1)\n"
        "  1: begin : g\n"
        "    ff clk, rst_n;\n"
        "      q, 1'b1, 1'b0;\n"
        "    endff\n"
        "  end\n"
        "endcase\n",
        "bare_case_ff.mhdl");
    auto& module = parser.module();
    INFO(parser.diagnosticSummary());
    REQUIRE_FALSE(parser.hasErrors());

    InferFixture fixture;
    const std::vector<Diagnostic> diagnostics =
        collectGenerateDiagnostics(module, fixture.db());
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics[0].code == "mhdl::infer.generate-unsupported");
  }

  {
    // Pure SystemVerilog bare generate constructs stay pass-through: the
    // procedural if/for statements inside them are not module-level generate
    // roots and are not diagnosed.
    MetaHDLParser parser(
        "input i;\n"
        "output o;\n"
        "if (1) begin : g\n"
        "  assign o = i;\n"
        "  always_comb begin\n"
        "    if (i) o = 1'b1;\n"
        "    else o = 1'b0;\n"
        "  end\n"
        "end\n"
        "for (genvar k = 0; k < 2; k++) begin : h\n"
        "  assign o = i;\n"
        "end\n",
        "bare_ok.mhdl");
    auto& module = parser.module();
    INFO(parser.diagnosticSummary());
    REQUIRE_FALSE(parser.hasErrors());

    InferFixture fixture;
    CHECK(collectGenerateDiagnostics(module, fixture.db()).empty());
  }
}
