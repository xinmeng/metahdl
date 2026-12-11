#include <catch2/catch_test_macros.hpp>

#include "mhdlc/options.hh"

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
