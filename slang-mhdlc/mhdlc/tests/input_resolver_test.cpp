#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include <unistd.h>

#include "mhdlc/input_resolver.hh"

namespace {

namespace fs = std::filesystem;

/// Creates a throwaway directory tree; removes it on destruction.
class TempTree {
public:
  TempTree(std::initializer_list<std::pair<const char*, const char*>> files) {
    static int counter = 0;
    root_ = fs::temp_directory_path() /
            ("mhdlc-test-" + std::to_string(::getpid()) + "-" + std::to_string(counter++));
    fs::create_directories(root_);
    for (const auto& [relPath, content] : files) {
      fs::path path = root_ / relPath;
      fs::create_directories(path.parent_path());
      std::ofstream(path) << content;
    }
  }

  ~TempTree() {
    std::error_code ec;
    fs::remove_all(root_, ec);
  }

  TempTree(const TempTree&) = delete;
  TempTree& operator=(const TempTree&) = delete;

  const fs::path& root() const { return root_; }

private:
  fs::path root_;
};

} // namespace

TEST_CASE("indexes directories and finds modules", "[input-resolver]") {
  TempTree tree({{"m/top.mhdl", ""}, {"p/sub/leaf.v", ""}});
  mhdlc::InputResolver r((tree.root() / "m").string(), {(tree.root() / "p").string()}, {},
                         false);
  r.scan();
  REQUIRE(r.findModuleFile("top").has_value());
  REQUIRE(r.findModuleFile("leaf").has_value());
  REQUIRE_FALSE(r.findModuleFile("missing").has_value());
  REQUIRE(r.allFiles().size() == 2);
}

TEST_CASE("duplicate module hits need -F", "[input-resolver]") {
  TempTree tree({{"m/dup.v", ""}, {"m/sub/dup.sv", ""}, {"p/other.mhdl", ""}});

  mhdlc::InputResolver strict((tree.root() / "m").string(), {}, {}, false);
  strict.scan();
  REQUIRE_THROWS_AS(strict.findModuleFile("dup"), mhdlc::UsageError);

  mhdlc::InputResolver firstWins((tree.root() / "m").string(), {}, {}, true);
  firstWins.scan();
  auto found = firstWins.findModuleFile("dup");
  REQUIRE(found.has_value());
  // -F picks the first hit in sorted scan order.
  REQUIRE(found->ends_with("m/dup.v"));
}

TEST_CASE("findFile searches direct, include, base and filename index", "[input-resolver]") {
  TempTree tree({{"m/x.v", ""},
                 {"p/sub/leaf.v", ""},
                 {"inc/header.vh", ""},
                 {"unrelated.txt", ""}});
  mhdlc::InputResolver r((tree.root() / "m").string(), {(tree.root() / "p").string()},
                         {(tree.root() / "inc").string()}, false);
  r.scan();

  auto direct = r.findFile((tree.root() / "p/sub/leaf.v").string());
  REQUIRE(direct.has_value());
  REQUIRE(*direct == (tree.root() / "p/sub/leaf.v").string());

  auto included = r.findFile("header.vh");
  REQUIRE(included.has_value());
  REQUIRE(*included == (tree.root() / "inc/header.vh").string());

  auto fromBase = r.findFile("x.v");
  REQUIRE(fromBase.has_value());
  REQUIRE(*fromBase == (tree.root() / "m/x.v").string());

  auto indexed = r.findFile("leaf.v");
  REQUIRE(indexed.has_value());
  REQUIRE(*indexed == (tree.root() / "p/sub/leaf.v").string());

  REQUIRE_FALSE(r.findFile("nope.v").has_value());
}

TEST_CASE("missing base directory throws UsageError", "[input-resolver]") {
  TempTree tree({{"m/top.v", ""}});
  mhdlc::InputResolver r((tree.root() / "does-not-exist").string(), {}, {}, false);
  REQUIRE_THROWS_AS(r.scan(), mhdlc::UsageError);
}
