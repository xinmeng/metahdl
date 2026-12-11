#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mhdlc/driver.hh"
#include "mhdlc/options.hh"
#include "slang/ast/Compilation.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/text/SourceManager.h"
#include "test_util.hh"

namespace fs = std::filesystem;

namespace {

std::string readFile(const fs::path& path) {
  std::ifstream input(path, std::ios::binary);
  REQUIRE(input);
  return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

/// Parses and elaborates generated files together, returning the first error
/// code as text. Each module is a (file name, text) pair; names keep their
/// .sv/.v suffix so slang selects the right language version.
std::string elaborationError(const std::vector<std::pair<std::string, std::string>>& modules) {
  auto sourceManager = std::make_shared<slang::SourceManager>();
  slang::ast::CompilationOptions options;
  options.flags = slang::ast::CompilationFlags::AllowTopLevelIfacePorts;
  options.errorLimit = 64;
  slang::ast::Compilation compilation(options);

  for (const auto& [name, text] : modules) {
    auto tree = slang::syntax::SyntaxTree::fromFileInMemory(text, *sourceManager, name);
    if (!tree)
      return "failed to parse " + name;
    for (const auto& diagnostic : tree->diagnostics()) {
      if (diagnostic.isError())
        return std::string(slang::toString(diagnostic.code));
    }
    compilation.addSyntaxTree(tree);
  }
  for (const auto& diagnostic : compilation.getAllDiagnostics()) {
    if (diagnostic.isError())
      return std::string(slang::toString(diagnostic.code));
  }
  return {};
}

mhdlctest::TempTree makeFixture() {
  return mhdlctest::TempTree{
      {"mb/sub/top.mhdl",
       "input clk;\n"
       "input rst_n;\n"
       "input [7:0] d;\n"
       "output [7:0] q;\n"
       "output done;\n"
       "logic [7:0] sub_q;\n"
       "ff clk, rst_n;\n"
       "  q, d, 8'd0;\n"
       "endff\n"
       "assign done = sub_q[0];\n"
       "child u_child ( .clk(clk), .d(d), .q(sub_q) );\n"},
      {"mb/sub/child.mhdl",
       "input clk;\n"
       "input [7:0] d;\n"
       "output [7:0] q;\n"
       "assign q = d;\n"}};
}

mhdlc::Options makeOptions(const fs::path& root, bool verilog) {
  mhdlc::Options options;
  options.mhdlBase = (root / "mb").string();
  options.outputBase = (root / "out").string();
  options.verilog = verilog;
  options.files = {"sub/top.mhdl"};
  return options;
}

} // namespace

TEST_CASE("compiler mode writes parseable and elaborateable SystemVerilog",
          "[e2e][compile]") {
  mhdlctest::TempTree tree = makeFixture();
  mhdlc::Options options = makeOptions(tree.root(), /* verilog */ false);

  REQUIRE(mhdlc::runCompiler(options) == 0);

  const fs::path topPath = tree.root() / "out/sub/top.sv";
  const fs::path childPath = tree.root() / "out/sub/child.sv";
  REQUIRE(fs::exists(topPath));
  REQUIRE(fs::exists(childPath));

  const std::string top = readFile(topPath);
  const std::string child = readFile(childPath);
  CHECK(top.starts_with("module top"));
  CHECK(child.starts_with("module child"));
  CHECK(top.find("u_child") != std::string::npos);
  CHECK(top.find(".q(sub_q)") != std::string::npos);

  const std::string error =
      elaborationError({{"top.sv", top}, {"child.sv", child}});
  INFO(error);
  CHECK(error.empty());
}

TEST_CASE("compiler mode writes parseable and elaborateable Verilog 2001",
          "[e2e][compile]") {
  mhdlctest::TempTree tree = makeFixture();
  mhdlc::Options options = makeOptions(tree.root(), /* verilog */ true);

  REQUIRE(mhdlc::runCompiler(options) == 0);

  const fs::path topPath = tree.root() / "out/sub/top.v";
  const fs::path childPath = tree.root() / "out/sub/child.v";
  REQUIRE(fs::exists(topPath));
  REQUIRE(fs::exists(childPath));

  const std::string top = readFile(topPath);
  const std::string child = readFile(childPath);
  CHECK(top.starts_with("module top"));
  CHECK(top.find("input wire clk;") != std::string::npos);
  CHECK(top.find("always @") != std::string::npos);
  CHECK(top.find("always_ff") == std::string::npos);
  CHECK(child.find("logic") == std::string::npos);

  const std::string error =
      elaborationError({{"top.v", top}, {"child.v", child}});
  INFO(error);
  CHECK(error.empty());
}

TEST_CASE("-CL code location comments keep output parseable", "[e2e][compile]") {
  mhdlctest::TempTree tree = makeFixture();
  mhdlc::Options options = makeOptions(tree.root(), /* verilog */ false);
  options.codeLocation = true;

  REQUIRE(mhdlc::runCompiler(options) == 0);

  const std::string top = readFile(tree.root() / "out/sub/top.sv");
  const std::string child = readFile(tree.root() / "out/sub/child.sv");
  CHECK(top.find("// ") != std::string::npos);
  CHECK(top.find("top.mhdl:") != std::string::npos);
  const std::string error = elaborationError({{"top.sv", top}, {"child.sv", child}});
  INFO(error);
  CHECK(error.empty());
}
