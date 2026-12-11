#include <catch2/catch_test_macros.hpp>

#include <string>
#include <utility>

#include "mhdlc/input_resolver.hh"
#include "mhdlc/module_db.hh"
#include "test_util.hh"

TEST_CASE("lazily loads module interfaces through the resolver", "[module-db]") {
  mhdlctest::TempTree tree({
      {"m/top.v", "module top; leaf u_leaf(); endmodule\n"},
      {"m/leaf.v", "module leaf(input logic a, output logic b); endmodule\n"},
      {"m/mm.mhdl", "module mm(a); input a; endmodule\n"},
  });
  mhdlc::InputResolver resolver((tree.root() / "m").string(), {}, {}, false);
  resolver.scan();
  mhdlc::ModuleDB db(resolver);
  REQUIRE(db.parseCount() == 0);

  const auto* leaf = db.find("leaf");
  REQUIRE(leaf != nullptr);
  REQUIRE(leaf->name == "leaf");
  REQUIRE(leaf->sourcePath == (tree.root() / "m/leaf.v").string());
  REQUIRE(leaf->ports.size() == 2);
  REQUIRE(db.parseCount() == 1);

  const auto* cached = db.find("leaf");
  REQUIRE(cached == leaf);
  REQUIRE(db.parseCount() == 1);

  REQUIRE(db.find("missing") == nullptr);
  // .mhdl sources are not loaded in M0 (MetaHDL parsing lands in M1).
  REQUIRE(db.find("mm") == nullptr);
  REQUIRE(db.parseCount() == 1);
}

TEST_CASE("add() registers an interface without parsing", "[module-db]") {
  mhdlctest::TempTree tree({{"m/top.v", "module top; endmodule\n"}});
  mhdlc::InputResolver resolver((tree.root() / "m").string(), {}, {}, false);
  resolver.scan();
  mhdlc::ModuleDB db(resolver);

  mhdlc::ModuleInterface iface;
  iface.name = "virtual";
  iface.sourcePath = "<virtual>";
  mhdlc::PortInfo port;
  port.name = "clk";
  port.dir = mhdlc::PortDir::Input;
  iface.ports.push_back(port);
  db.add(std::move(iface));

  REQUIRE(db.parseCount() == 0);
  const auto* found = db.find("virtual");
  REQUIRE(found != nullptr);
  REQUIRE(found->ports.size() == 1);
  REQUIRE(db.parseCount() == 0);
}

TEST_CASE("propagates ambiguous module errors", "[module-db]") {
  mhdlctest::TempTree tree({{"m/a/dup.v", "module dup; endmodule\n"},
                            {"m/b/dup.v", "module dup; endmodule\n"}});
  mhdlc::InputResolver resolver((tree.root() / "m").string(), {}, {}, false);
  resolver.scan();
  mhdlc::ModuleDB db(resolver);
  REQUIRE_THROWS_AS(db.find("dup"), mhdlc::UsageError);
}

TEST_CASE("passes include paths and defines to IP parsing", "[module-db]") {
  mhdlctest::TempTree tree({
      {"m/inc/defs.svh", "`define W 4\n"},
      {"m/ip.v", "`include \"defs.svh\"\n"
                 "module ip(input logic [`W-1:0] d);\n"
                 "endmodule\n"},
      {"m/define_only.v", "`ifdef HAVE_WIDTH\n"
                          "module define_only(input logic [`DW-1:0] d);\n"
                          "endmodule\n"
                          "`else\n"
                          "module define_only(input logic d);\n"
                          "endmodule\n"
                          "`endif\n"},
  });
  mhdlc::InputResolver resolver((tree.root() / "m").string(), {}, {}, false);
  resolver.scan();

  mhdlc::ModuleDB noInclude(resolver);
  REQUIRE_THROWS_AS(noInclude.find("ip"), std::runtime_error);

  mhdlc::ModuleDB withInclude(resolver, {(tree.root() / "m/inc").string()});
  const auto* iface = withInclude.find("ip");
  REQUIRE(iface != nullptr);
  REQUIRE(iface->ports.size() == 1);
  REQUIRE(iface->ports[0].widthExpr == "4-1:0");

  mhdlc::ModuleDB withoutDefine(resolver);
  const auto* undefined = withoutDefine.find("define_only");
  REQUIRE(undefined != nullptr);
  REQUIRE(undefined->ports[0].widthExpr.empty());

  mhdlc::ModuleDB withDefine(resolver, {}, {"HAVE_WIDTH", "DW=7"});
  const auto* defined = withDefine.find("define_only");
  REQUIRE(defined != nullptr);
  REQUIRE(defined->ports[0].widthExpr == "7-1:0");
}
