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

std::vector<std::string> splitLines(std::string_view text) {
  std::vector<std::string> lines;
  size_t start = 0;
  while (start <= text.size()) {
    size_t end = text.find('\n', start);
    if (end == std::string_view::npos)
      end = text.size();
    lines.emplace_back(text.substr(start, end - start));
    if (end == text.size())
      break;
    start = end + 1;
  }
  return lines;
}

size_t lineIndexContaining(const std::vector<std::string>& lines, std::string_view needle) {
  for (size_t i = 0; i < lines.size(); ++i) {
    if (lines[i].find(needle) != std::string::npos)
      return i;
  }
  return lines.size();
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

TEST_CASE("-CL location comments precede the generated member", "[e2e][compile]") {
  mhdlctest::TempTree tree = makeFixture();
  mhdlc::Options options = makeOptions(tree.root(), /* verilog */ false);
  options.codeLocation = true;

  REQUIRE(mhdlc::runCompiler(options) == 0);

  const std::string top = readFile(tree.root() / "out/sub/top.sv");
  const std::vector<std::string> lines = splitLines(top);
  const std::string sourcePath = (tree.root() / "mb/sub/top.mhdl").string();

  // The generated instance line itself must not carry the comment; the
  // standalone `// file:line` comment and the line directive immediately
  // precede it.
  const size_t instance = lineIndexContaining(lines, "child u_child");
  REQUIRE(instance < lines.size());
  CHECK(lines[instance].find("//") == std::string::npos);
  REQUIRE(instance >= 2);
  CHECK(lines[instance - 1] == "`line 11 \"" + sourcePath + "\" 0");
  CHECK(lines[instance - 2] == "// " + sourcePath + ":11");

  // An unmodified member between two synthesized chunks stays on its own line.
  const size_t assign = lineIndexContaining(lines, "assign done = sub_q[0];");
  REQUIRE(assign < lines.size());
  CHECK(lines[assign].find("//") == std::string::npos);

  // The ff block is anchored the same way.
  const size_t ff = lineIndexContaining(lines, "always_ff");
  REQUIRE(ff < lines.size());
  REQUIRE(ff >= 2);
  CHECK(lines[ff - 1] == "`line 7 \"" + sourcePath + "\" 0");
  CHECK(lines[ff - 2] == "// " + sourcePath + ":7");

  const std::string child = readFile(tree.root() / "out/sub/child.sv");
  const std::string error = elaborationError({{"top.sv", top}, {"child.sv", child}});
  INFO(error);
  CHECK(error.empty());
}

TEST_CASE("line directives map generated code to the .mhdl source by default",
          "[e2e][compile]") {
  mhdlctest::TempTree tree = makeFixture();
  mhdlc::Options options = makeOptions(tree.root(), /* verilog */ false);

  REQUIRE(mhdlc::runCompiler(options) == 0);

  const std::string top = readFile(tree.root() / "out/sub/top.sv");
  const std::string child = readFile(tree.root() / "out/sub/child.sv");
  const std::string topPath = (tree.root() / "mb/sub/top.mhdl").string();
  const std::string childPath = (tree.root() / "mb/sub/child.mhdl").string();

  // Declaration section anchors to file line 1; lowered chunks anchor to
  // their node start line.
  CHECK(top.find("`line 1 \"" + topPath + "\" 0") != std::string::npos);
  CHECK(top.find("`line 7 \"" + topPath + "\" 0") != std::string::npos);
  CHECK(top.find("`line 11 \"" + topPath + "\" 0") != std::string::npos);
  CHECK(child.find("`line 1 \"" + childPath + "\" 0") != std::string::npos);

  const std::string error = elaborationError({{"top.sv", top}, {"child.sv", child}});
  INFO(error);
  CHECK(error.empty());
}

TEST_CASE("-L suppresses line directives", "[e2e][compile]") {
  mhdlctest::TempTree tree = makeFixture();
  mhdlc::Options options = makeOptions(tree.root(), /* verilog */ false);
  options.noLineDirective = true;

  REQUIRE(mhdlc::runCompiler(options) == 0);

  const std::string top = readFile(tree.root() / "out/sub/top.sv");
  const std::string child = readFile(tree.root() / "out/sub/child.sv");
  CHECK(top.find("`line") == std::string::npos);
  CHECK(child.find("`line") == std::string::npos);

  const std::string error = elaborationError({{"top.sv", top}, {"child.sv", child}});
  INFO(error);
  CHECK(error.empty());
}

TEST_CASE("package declarations are hoisted above the module",
          "[e2e][compile][package]") {
  mhdlctest::TempTree tree(
      {{"mb/pkg.mhdl",
        "package pkg;\n"
        "  localparam W = 8;\n"
        "endpackage\n"
        "import pkg::*;\n"
        "input [W-1:0] a;\n"
        "output o;\n"
        "assign o = a[0];\n"}});

  mhdlc::Options options;
  options.mhdlBase = (tree.root() / "mb").string();
  options.outputBase = (tree.root() / "out").string();
  options.files = {"pkg.mhdl"};

  REQUIRE(mhdlc::runCompiler(options) == 0);

  const fs::path path = tree.root() / "out/pkg.sv";
  REQUIRE(fs::exists(path));
  const std::string sv = readFile(path);
  const size_t package = sv.find("package pkg;");
  const size_t module = sv.find("module pkg");
  const size_t import = sv.find("import pkg::*;");
  REQUIRE(package != std::string::npos);
  REQUIRE(module != std::string::npos);
  REQUIRE(import != std::string::npos);
  CHECK(package < module);
  CHECK(module < import);
  CHECK(sv.find("input logic [W - 1:0] a;") != std::string::npos);

  // The package/import/declaration order must be legal SystemVerilog.
  const std::string error = elaborationError({{"pkg.sv", sv}});
  INFO(error);
  CHECK(error.empty());

  // Verilog-2001 has no package spelling: fail closed without output.
  mhdlc::Options verilog = options;
  verilog.verilog = true;
  REQUIRE(mhdlc::runCompiler(verilog) == 1);
  CHECK_FALSE(fs::exists(tree.root() / "out/pkg.v"));
}

TEST_CASE("unsupported declaration widths fail closed without output",
          "[e2e][compile][width]") {
  mhdlctest::TempTree tree({
      {"mb/mda.mhdl",
       "input logic [3:0][7:0] bus;\n"
       "output o;\n"
       "assign o = bus[0][0];\n"},
      {"mb/struct.mhdl",
       "input pair_t din;\n"
       "output o;\n"
       "assign o = din.f[0];\n"},
      {"mb/named.mhdl",
       "pair_t p;\n"
       "input i;\n"
       "output o;\n"
       "assign p = i;\n"
       "assign o = p.f[0];\n"},
  });

  for (const char* name : {"mda.mhdl", "struct.mhdl", "named.mhdl"}) {
    INFO(name);
    mhdlc::Options options;
    options.mhdlBase = (tree.root() / "mb").string();
    options.outputBase = (tree.root() / "out").string();
    options.files = {name};
    REQUIRE(mhdlc::runCompiler(options) == 1);
    const std::string stem = fs::path(name).stem().string();
    CHECK_FALSE(fs::exists(tree.root() / "out" / (stem + ".sv")));
  }
}
