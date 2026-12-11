#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "infer_test_util.hh"
#include "mhdlc/driver.hh"
#include "mhdlc/driver/metahdl_vars.hh"
#include "mhdlc/options.hh"
#include "test_util.hh"

namespace fs = std::filesystem;

namespace {

std::string readFile(const fs::path& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input)
    return {};
  return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

size_t countCode(const std::vector<mhdlc::ControlDiagnostic>& diagnostics,
                 std::string_view code) {
  size_t count = 0;
  for (const auto& diagnostic : diagnostics) {
    if (diagnostic.code == code)
      ++count;
  }
  return count;
}

mhdlc::Options makeOptions(const fs::path& root, std::string file) {
  mhdlc::Options options;
  options.mhdlBase = (root / "mb").string();
  options.outputBase = (root / "out").string();
  options.files = {std::move(file)};
  return options;
}

bool hasOutput(const fs::path& root, std::string_view name) {
  return fs::exists(root / "out" / name);
}

} // namespace

TEST_CASE("metahdl variables use manual defaults", "[metahdl-vars]") {
  mhdlc::test::MetaHDLParser parser("input i;\n", "defaults.mhdl");
  REQUIRE_FALSE(parser.hasErrors());

  const mhdlc::MetaHDLVariables variables =
      mhdlc::parseMetaHDLVariables(parser.module(), "defaults");
  CHECK(variables.modname == "defaults");
  CHECK(variables.outfile == "defaults");
  CHECK_FALSE(variables.portCheck);
  CHECK(variables.hierarchyDepth == 300);
  CHECK(variables.clock == "clock");
  CHECK(variables.reset == "reset_n");
  CHECK(variables.relaxedFsm);
  CHECK(variables.diagnostics.empty());
  CHECK(variables.actions.empty());
}

TEST_CASE("last MVAR assignment wins and EVAR strings are recorded", "[metahdl-vars]") {
  mhdlc::test::MetaHDLParser parser(
      "metahdl modname = first;\n"
      "metahdl outfile = first_out;\n"
      "metahdl modname = second;\n"
      "metahdl outfile = second_out;\n"
      "metahdl portchk;\n"
      "metahdl + portchk;\n"
      "metahdl hierachydepth = 42;\n"
      "metahdl clock = clk_a;\n"
      "metahdl reset = rst_b;\n"
      "metahdl - relaxedfsm;\n",
      "vars.mhdl");
  REQUIRE_FALSE(parser.hasErrors());

  const mhdlc::MetaHDLVariables variables =
      mhdlc::parseMetaHDLVariables(parser.module(), "vars");
  CHECK(variables.modname == "second");
  CHECK(variables.outfile == "second_out");
  CHECK(variables.portCheck);
  CHECK(variables.hierarchyDepth == 42);
  CHECK(variables.clock == "clk_a");
  CHECK(variables.reset == "rst_b");
  CHECK_FALSE(variables.relaxedFsm);
  CHECK(variables.diagnostics.empty());
}

TEST_CASE("unknown and mistyped metahdl variables are diagnosed", "[metahdl-vars]") {
  mhdlc::test::MetaHDLParser parser(
      "metahdl mysetting;\n"
      "metahdl + modname;\n"
      "metahdl + clock;\n"
      "metahdl hierachydepth = abc;\n"
      "metahdl exitonwarning = maybe;\n",
      "bad_vars.mhdl");
  REQUIRE_FALSE(parser.hasErrors());

  const mhdlc::MetaHDLVariables variables =
      mhdlc::parseMetaHDLVariables(parser.module(), "bad_vars");
  CHECK(countCode(variables.diagnostics, "mhdl::driver.unknown-control") == 1);
  CHECK(countCode(variables.diagnostics, "mhdl::driver.control-type") == 2);
  CHECK(countCode(variables.diagnostics, "mhdl::driver.control-value") == 2);
  for (const auto& diagnostic : variables.diagnostics)
    CHECK(diagnostic.location.valid());
}

TEST_CASE("metahdl message and exit actions keep source order", "[metahdl-vars]") {
  mhdlc::test::MetaHDLParser parser(
      "metahdl message \"one\";\n"
      "metahdl exit;\n"
      "metahdl message \"two\";\n",
      "actions.mhdl");
  REQUIRE_FALSE(parser.hasErrors());

  const mhdlc::MetaHDLVariables variables =
      mhdlc::parseMetaHDLVariables(parser.module(), "actions");
  REQUIRE(variables.actions.size() == 3);
  CHECK(variables.actions[0].kind == mhdlc::ControlActionKind::Message);
  CHECK(variables.actions[0].text == "\"one\"");
  CHECK(variables.actions[1].kind == mhdlc::ControlActionKind::Exit);
  CHECK(variables.actions[2].kind == mhdlc::ControlActionKind::Message);
  CHECK(variables.actions[2].text == "\"two\"");
  REQUIRE(variables.exit);
}

TEST_CASE("modname and outfile rename the generated module and file",
          "[metahdl-vars][driver]") {
  mhdlctest::TempTree tree{
      {"mb/top.mhdl",
       "metahdl modname = renamed_mod;\n"
       "metahdl outfile = renamed_file;\n"
       "input i;\n"
       "output o;\n"
       "assign o = i;\n"}};
  REQUIRE(mhdlc::runCompiler(makeOptions(tree.root(), "top.mhdl")) == 0);

  const fs::path output = tree.root() / "out/renamed_file.sv";
  REQUIRE(fs::exists(output));
  CHECK(readFile(output).starts_with("module renamed_mod"));
}

TEST_CASE("portchk reports missing ports as errors", "[metahdl-vars][driver]") {
  mhdlctest::TempTree good{
      {"mb/good.mhdl",
       "metahdl + portchk;\n"
       "input i;\n"
       "output o;\n"
       "assign o = i;\n"}};
  CHECK(mhdlc::runCompiler(makeOptions(good.root(), "good.mhdl")) == 0);
  CHECK(hasOutput(good.root(), "good.sv"));

  mhdlctest::TempTree bad{
      {"mb/bad.mhdl",
       "metahdl + portchk;\n"
       "input i;\n"
       "output o;\n"}};
  CHECK(mhdlc::runCompiler(makeOptions(bad.root(), "bad.mhdl")) == 1);
  CHECK_FALSE(hasOutput(bad.root(), "bad.sv"));
}

TEST_CASE("bare portchk keeps an earlier + portchk assignment",
          "[metahdl-vars][driver]") {
  mhdlctest::TempTree tree{
      {"mb/bare.mhdl",
       "metahdl + portchk;\n"
       "metahdl portchk;\n"
       "input i;\n"
       "output o;\n"}};
  CHECK(mhdlc::runCompiler(makeOptions(tree.root(), "bare.mhdl")) == 1);
  CHECK_FALSE(hasOutput(tree.root(), "bare.sv"));
}

TEST_CASE("exitonwarning escalates warnings in its source range",
          "[metahdl-vars][driver]") {
  mhdlctest::TempTree enabled{
      {"mb/warn.mhdl",
       "metahdl + exitonwarning;\n"
       "input [7:0] i;\n"
       "output [3:0] o;\n"
       "assign o = i;\n"}};
  CHECK(mhdlc::runCompiler(makeOptions(enabled.root(), "warn.mhdl")) == 1);

  mhdlctest::TempTree disabled{
      {"mb/warn.mhdl",
       "metahdl + exitonwarning;\n"
       "metahdl - exitonwarning;\n"
       "input [7:0] i;\n"
       "output [3:0] o;\n"
       "assign o = i;\n"}};
  CHECK(mhdlc::runCompiler(makeOptions(disabled.root(), "warn.mhdl")) == 0);
}

TEST_CASE("exitonlintwarning escalates lint warnings only", "[metahdl-vars][driver]") {
  mhdlctest::TempTree enabled{
      {"mb/lint.mhdl",
       "input i;\n"
       "metahdl + exitonlintwarning;\n"
       "output o;\n"
       "assign o = i;\n"}};
  CHECK(mhdlc::runCompiler(makeOptions(enabled.root(), "lint.mhdl")) == 1);

  mhdlctest::TempTree disabled{
      {"mb/lint.mhdl",
       "input i;\n"
       "output o;\n"
       "assign o = i;\n"}};
  CHECK(mhdlc::runCompiler(makeOptions(disabled.root(), "lint.mhdl")) == 0);
}

TEST_CASE("hierachydepth limits instantiation depth", "[metahdl-vars][driver]") {
  mhdlctest::TempTree tree{
      {"mb/top.mhdl",
       "input i;\n"
       "output o;\n"
       "mid u_mid ( .i(i), .o(o) );\n"},
      {"mb/mid.mhdl",
       "metahdl hierachydepth = 1;\n"
       "input i;\n"
       "output o;\n"
       "leaf u_leaf ( .i(i), .o(o) );\n"},
      {"mb/leaf.mhdl",
       "input i;\n"
       "output o;\n"
       "assign o = i;\n"}};
  CHECK(mhdlc::runCompiler(makeOptions(tree.root(), "top.mhdl")) == 1);
  CHECK_FALSE(hasOutput(tree.root(), "top.sv"));
  CHECK_FALSE(hasOutput(tree.root(), "mid.sv"));
}

TEST_CASE("metahdl exit stops compilation with exit code 1", "[metahdl-vars][driver]") {
  mhdlctest::TempTree tree{
      {"mb/stop.mhdl",
       "metahdl exit;\n"
       "input i;\n"
       "output o;\n"
       "assign o = i;\n"}};
  CHECK(mhdlc::runCompiler(makeOptions(tree.root(), "stop.mhdl")) == 1);
  CHECK_FALSE(hasOutput(tree.root(), "stop.sv"));
}

TEST_CASE("metahdl parse reports not supported in M1", "[metahdl-vars][driver]") {
  mhdlctest::TempTree tree{
      {"mb/parse.mhdl", "metahdl parse \"mkhdl -o out\";\n"}};
  CHECK(mhdlc::runCompiler(makeOptions(tree.root(), "parse.mhdl")) == 1);
  CHECK_FALSE(hasOutput(tree.root(), "parse.sv"));
}
