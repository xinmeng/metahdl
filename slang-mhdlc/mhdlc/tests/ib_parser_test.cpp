#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <string>

#include "mhdlc/ib_parser.hh"
#include "test_util.hh"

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

TEST_CASE("ANSI port inherits previous type only when fully omitted", "[ib-parser]") {
  auto mixed = mhdlc::parseIbInterface(fixture("inherit_ip.sv"), "inherit_ip");
  REQUIRE(mixed.ports.size() == 3);

  REQUIRE(mixed.ports[0].name == "a");
  REQUIRE(mixed.ports[0].dir == mhdlc::PortDir::Input);
  REQUIRE(mixed.ports[0].typeText == "logic");
  REQUIRE(mixed.ports[0].widthExpr == "7:0");

  REQUIRE(mixed.ports[1].name == "b");
  REQUIRE(mixed.ports[1].dir == mhdlc::PortDir::Input);
  REQUIRE(mixed.ports[1].typeText.empty());
  REQUIRE(mixed.ports[1].widthExpr.empty());

  REQUIRE(mixed.ports[2].name == "c");
  REQUIRE(mixed.ports[2].dir == mhdlc::PortDir::Output);
  REQUIRE(mixed.ports[2].widthExpr.empty());

  auto inherited = mhdlc::parseIbInterface(fixture("inherit_ip.sv"), "inherit_all_ip");
  REQUIRE(inherited.ports.size() == 3);
  REQUIRE(inherited.ports[1].name == "b");
  REQUIRE(inherited.ports[1].dir == mhdlc::PortDir::Input);
  REQUIRE(inherited.ports[1].typeText == "logic");
  REQUIRE(inherited.ports[1].widthExpr == "7:0");

  auto varPort = mhdlc::parseIbInterface(fixture("inherit_ip.sv"), "var_ip");
  REQUIRE(varPort.ports.size() == 2);
  REQUIRE(varPort.ports[1].name == "b");
  REQUIRE(varPort.ports[1].dir == mhdlc::PortDir::Input);
  REQUIRE(varPort.ports[1].typeText.empty());
  REQUIRE(varPort.ports[1].widthExpr.empty());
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

TEST_CASE("resolves includes through the caller's include paths", "[ib-parser]") {
  mhdlctest::TempTree tree({
      {"ip/inc/widths.svh", "`define WIDTH 16\n"},
      {"ip/wrapped_ip.sv", "`include \"widths.svh\"\n"
                           "module wrapped_ip (\n"
                           "  input  logic [`WIDTH-1:0] din,\n"
                           "  output logic [`WIDTH-1:0] dout\n"
                           ");\n"
                           "endmodule\n"},
  });
  const std::string ipFile = (tree.root() / "ip/wrapped_ip.sv").string();
  // Without -I, DWC-style root-relative includes cannot be found.
  REQUIRE_THROWS_AS(mhdlc::parseIbInterface(ipFile, "wrapped_ip"), std::runtime_error);

  auto wrapped = mhdlc::parseIbInterface(ipFile, "wrapped_ip",
                                         {(tree.root() / "ip/inc").string()});
  REQUIRE(wrapped.ports.size() == 2);
  REQUIRE(wrapped.ports[0].name == "din");
  REQUIRE(wrapped.ports[0].dir == mhdlc::PortDir::Input);
  REQUIRE(wrapped.ports[0].typeText == "logic");
  // Macro-expanded ranges span preprocessor buffers; the extracted text is the
  // expanded expression (16-1:0), not the macro usage (`WIDTH-1:0).
  REQUIRE(wrapped.ports[0].widthExpr == "16-1:0");
  REQUIRE(wrapped.ports[1].dir == mhdlc::PortDir::Output);
}

TEST_CASE("applies -D predefines to IP sources", "[ib-parser]") {
  mhdlctest::TempTree tree({
      {"ip/defined_ip.sv", "`ifdef HAVE_WIDTH\n"
                           "module defined_ip (input logic [`DW-1:0] d);\n"
                           "endmodule\n"
                           "`else\n"
                           "module defined_ip (input logic d);\n"
                           "endmodule\n"
                           "`endif\n"},
  });
  const std::string ipFile = (tree.root() / "ip/defined_ip.sv").string();

  auto fallback = mhdlc::parseIbInterface(ipFile, "defined_ip");
  REQUIRE(fallback.ports.size() == 1);
  REQUIRE(fallback.ports[0].widthExpr.empty());

  auto defined = mhdlc::parseIbInterface(ipFile, "defined_ip", {},
                                         {"HAVE_WIDTH", "DW=8"});
  REQUIRE(defined.ports.size() == 1);
  REQUIRE(defined.ports[0].widthExpr == "8-1:0");
}
