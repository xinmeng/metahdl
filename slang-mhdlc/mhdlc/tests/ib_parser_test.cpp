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

TEST_CASE("keeps every simple packed dimension and flags unresolved types",
          "[ib-parser][width]") {
  mhdlctest::TempTree tree({
      {"ip/typed_ip.sv",
       "module typed_ip (\n"
       "  input  logic [3:0][7:0] bus,\n"
       "  input  logic [W-1:0]    d,\n"
       "  input  pair_t           s,\n"
       "  input  pair_t           s2,\n"
       "  output logic [3:0][7:0] out\n"
       ");\n"
       "endmodule\n"},
  });
  auto iface = mhdlc::parseIbInterface((tree.root() / "ip/typed_ip.sv").string(),
                                       "typed_ip");
  REQUIRE(iface.ports.size() == 5);

  // Multi-dimensional packed arrays keep all dimensions; evalRangeText
  // multiplies them when the connection width is formed.
  REQUIRE(iface.ports[0].name == "bus");
  CHECK(iface.ports[0].widthExpr == "3:0][7:0");
  CHECK_FALSE(iface.ports[0].widthUnknown);
  REQUIRE(iface.ports[4].name == "out");
  CHECK(iface.ports[4].widthExpr == "3:0][7:0");
  CHECK_FALSE(iface.ports[4].widthUnknown);

  REQUIRE(iface.ports[1].name == "d");
  CHECK(iface.ports[1].widthExpr == "W-1:0");
  CHECK_FALSE(iface.ports[1].widthUnknown);

  // A named type has no width M1 can resolve; the type text is kept.
  for (const auto& port : {iface.ports[2], iface.ports[3]}) {
    CHECK(port.typeText == "pair_t");
    CHECK(port.widthExpr.empty());
    CHECK(port.widthUnknown);
  }
}

TEST_CASE("predefined integer ports keep their keyword width",
          "[ib-parser][width]") {
  mhdlctest::TempTree tree({
      {"ip/predef_ip.sv",
       "module predef_ip (\n"
       "  input  int      d,\n"
       "  input  byte     b,\n"
       "  input  shortint s,\n"
       "  input  longint  l,\n"
       "  input  time     t,\n"
       "  input  integer  i,\n"
       "  input  logic    lg,\n"
       "  input  bit      bt,\n"
       "  output logic    o\n"
       ");\n"
       "endmodule\n"
       "module predef_nonansi (d, b, i, lg);\n"
       "  input integer d;\n"
       "  input byte    b;\n"
       "  input int     i;\n"
       "  input logic   lg;\n"
       "endmodule\n"},
  });
  auto iface = mhdlc::parseIbInterface((tree.root() / "ip/predef_ip.sv").string(),
                                       "predef_ip");
  REQUIRE(iface.ports.size() == 9);
  CHECK(iface.ports[0].widthExpr == "31:0");
  CHECK(iface.ports[1].widthExpr == "7:0");
  CHECK(iface.ports[2].widthExpr == "15:0");
  CHECK(iface.ports[3].widthExpr == "63:0");
  CHECK(iface.ports[4].widthExpr == "63:0");
  CHECK(iface.ports[5].widthExpr == "31:0");
  // 1-bit types without dimensions keep the empty (scalar) width text.
  CHECK(iface.ports[6].widthExpr.empty());
  CHECK(iface.ports[7].widthExpr.empty());
  CHECK(iface.ports[8].widthExpr.empty());
  for (const auto& port : iface.ports)
    CHECK_FALSE(port.widthUnknown);

  auto legacy = mhdlc::parseIbInterface((tree.root() / "ip/predef_ip.sv").string(),
                                        "predef_nonansi");
  REQUIRE(legacy.ports.size() == 4);
  CHECK(legacy.ports[0].widthExpr == "31:0");
  CHECK(legacy.ports[1].widthExpr == "7:0");
  CHECK(legacy.ports[2].widthExpr == "31:0");
  CHECK(legacy.ports[3].widthExpr.empty());
}
