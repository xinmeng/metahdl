#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <string>
#include <vector>

#include "mhdlc/options.hh"
#include "test_util.hh"

TEST_CASE("parses mhdlc-compatible options", "[options]") {
  const char* argv[] = {"slang-mhdlc", "-mb", "m", "-ib", "p1", "-ib", "p2",
                        "-I", "inc", "-o", "out", "-D", "WIDTH=8",
                        "-f", "files.lst", "-verilog", "top.mhdl"};
  auto o = mhdlc::parseCommandLine(17, const_cast<char**>(argv));
  REQUIRE(o.mhdlBase == "m");
  REQUIRE(o.ipBases == std::vector<std::string>{"p1", "p2"});
  REQUIRE(o.includePaths == std::vector<std::string>{"inc"});
  REQUIRE(o.outputBase == "out");
  REQUIRE(o.defines == std::vector<std::string>{"WIDTH=8"});
  REQUIRE(o.fileLists == std::vector<std::string>{"files.lst"});
  REQUIRE(o.files == std::vector<std::string>{"top.mhdl"});
  REQUIRE(o.verilog);
}

TEST_CASE("design-analysis-mode captures remaining args", "[options]") {
  const char* argv[] = {"slang-mhdlc", "design-analysis-mode", "--interactive"};
  auto o = mhdlc::parseCommandLine(3, const_cast<char**>(argv));
  REQUIRE(o.analysisMode);
  REQUIRE(o.analysisArgs == std::vector<std::string>{"--interactive"});
}

TEST_CASE("unknown option throws UsageError", "[options]") {
  const char* argv[] = {"slang-mhdlc", "--bogus"};
  REQUIRE_THROWS_AS(mhdlc::parseCommandLine(2, const_cast<char**>(argv)),
                    mhdlc::UsageError);
}

TEST_CASE("compiler mode requires -mb", "[options]") {
  const char* argv[] = {"slang-mhdlc", "top.mhdl"};
  REQUIRE_THROWS_AS(mhdlc::parseCommandLine(2, const_cast<char**>(argv)),
                    mhdlc::UsageError);
}

TEST_CASE("rejects invalid -d value", "[options]") {
  const char* argv[] = {"slang-mhdlc", "-mb", "m", "-d", "ml", "top.mhdl"};
  REQUIRE_THROWS_AS(mhdlc::parseCommandLine(5, const_cast<char**>(argv)),
                    mhdlc::UsageError);
}

TEST_CASE("preprocessor include paths follow the legacy search order",
          "[options][include]") {
  mhdlctest::TempTree tree({
      {"mb/sub2/b.mhdl", ""},
      {"mb/a.mhdl", ""},
      {"ib/z/x.sv", ""},
      {"inc/.keep", ""},
      {"env/e.mhdl", ""},
  });
  mhdlc::Options opt;
  opt.mhdlBase = (tree.root() / "mb").string();
  opt.ipBases = {(tree.root() / "ib").string()};
  const std::string include = (tree.root() / "inc").string();
  opt.includePaths = {include, include}; // duplicates collapse

  const std::string envDir = (tree.root() / "env").string();
  ::setenv("METAHDL_SEARCH_PATH", envDir.c_str(), 1);
  const std::vector<std::string> paths = mhdlc::preprocessorIncludePaths(opt);
  ::unsetenv("METAHDL_SEARCH_PATH");

  REQUIRE(paths.size() == 6);
  CHECK(paths[0] == include);
  CHECK(paths[1] == (tree.root() / "mb").string());
  CHECK(paths[2] == (tree.root() / "mb/sub2").string());
  CHECK(paths[3] == (tree.root() / "ib").string());
  CHECK(paths[4] == (tree.root() / "ib/z").string());
  CHECK(paths[5] == envDir);
}

TEST_CASE("invalid METAHDL_SEARCH_PATH entries are skipped with a warning",
          "[options][include]") {
  mhdlctest::TempTree tree({{"mb/top.mhdl", ""}});
  mhdlc::Options opt;
  opt.mhdlBase = (tree.root() / "mb").string();

  const std::string searchPath =
      "/nonexistent-mhdlc-search-dir " + (tree.root() / "mb").string();
  ::setenv("METAHDL_SEARCH_PATH", searchPath.c_str(), 1);
  const std::vector<std::string> paths = mhdlc::preprocessorIncludePaths(opt);
  ::unsetenv("METAHDL_SEARCH_PATH");

  // The invalid entry is dropped; the valid one is deduplicated against the
  // -mb tree.
  REQUIRE(paths.size() == 1);
  CHECK(paths[0] == (tree.root() / "mb").string());
}
