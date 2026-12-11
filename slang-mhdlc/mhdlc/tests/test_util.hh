#pragma once

#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <string>
#include <utility>

namespace mhdlctest {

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

} // namespace mhdlctest
