#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <string>

#include "mhdlc/ib_parser.hh"

namespace {

std::string fixture(const char* name) {
  return (std::filesystem::path(__FILE__).parent_path() / "fixtures" / name).string();
}

} // namespace

TEST_CASE("extracts ANSI and non-ANSI interfaces", "[ib-parser]") {
  auto ansi = mhdlc::parseIbInterface(fixture("basic_ip.sv"), "basic_ip");
  REQUIRE(ansi.name == "basic_ip");
  REQUIRE(ansi.ports.size() == 3);
  REQUIRE(ansi.ports[1].name == "din");
  REQUIRE(ansi.ports[1].dir == mhdlc::PortDir::Input);
  REQUIRE(ansi.ports[1].widthExpr == "W-1:0");
  REQUIRE(ansi.ports[1].typeText == "logic");
  REQUIRE(ansi.params.at(0).name == "W");
  REQUIRE(ansi.params.at(0).defaultExpr == "8");

  auto legacy = mhdlc::parseIbInterface(fixture("basic_ip.sv"), "legacy_ip");
  REQUIRE(legacy.name == "legacy_ip");
  REQUIRE(legacy.ports.size() == 3);
  REQUIRE(legacy.ports[0].widthExpr == "N-1:0");
  REQUIRE(legacy.ports[1].dir == mhdlc::PortDir::Input);
  REQUIRE(legacy.ports[2].dir == mhdlc::PortDir::Output);
  REQUIRE(legacy.ports[2].widthExpr == "N-1:0");
  REQUIRE(legacy.params.size() == 1);
  REQUIRE(legacy.params[0].name == "N");
  REQUIRE(legacy.params[0].defaultExpr == "4");
}

TEST_CASE("extracts every module in a file", "[ib-parser]") {
  auto interfaces = mhdlc::parseIbInterfaces(fixture("basic_ip.sv"));
  REQUIRE(interfaces.size() == 2);
  REQUIRE(interfaces[0].name == "basic_ip");
  REQUIRE(interfaces[1].name == "legacy_ip");
  REQUIRE(interfaces[1].sourcePath == fixture("basic_ip.sv"));
}

TEST_CASE("unknown module throws and unreadable file throws", "[ib-parser]") {
  REQUIRE_THROWS_AS(mhdlc::parseIbInterface(fixture("basic_ip.sv"), "nope"),
                    std::runtime_error);
  REQUIRE_THROWS_AS(mhdlc::parseIbInterfaces(fixture("does-not-exist.sv")),
                    std::runtime_error);
}
