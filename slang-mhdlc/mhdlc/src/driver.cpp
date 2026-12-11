#include "mhdlc/driver.hh"

#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "mhdlc/ib_parser.hh"
#include "mhdlc/input_resolver.hh"
#include "mhdlc/module_db.hh"

namespace mhdlc {
namespace {

namespace fs = std::filesystem;

void logInterfaces(const Options& opt, const std::vector<ModuleInterface>& interfaces) {
  if (opt.logFile.empty())
    return;

  std::ofstream log(opt.logFile, std::ios_base::app);
  if (!log) {
    std::fprintf(stderr, "slang-mhdlc: cannot open log file '%s'\n", opt.logFile.c_str());
    return;
  }
  for (const auto& interface : interfaces) {
    log << interface.name << ' ' << interface.sourcePath
        << " ports=" << interface.ports.size() << " params=" << interface.params.size()
        << '\n';
  }
}

} // namespace

int runCompiler(const Options& opt) {
  InputResolver resolver(opt.mhdlBase, opt.ipBases, opt.includePaths, opt.fastDepend);
  resolver.scan();
  ModuleDB moduleDb(resolver);

  int status = 0;
  for (const auto& file : opt.files) {
    auto resolved = resolver.findFile(file);
    if (!resolved) {
      std::fprintf(stderr, "slang-mhdlc: cannot find file '%s'\n", file.c_str());
      status = 1;
      continue;
    }

    const std::string extension = fs::path(*resolved).extension().string();
    if (extension == ".mhdl") {
      std::fprintf(stderr, "slang-mhdlc: MetaHDL parsing is not implemented yet (M1)\n");
      status = 1;
    }
    else if (extension == ".v" || extension == ".sv") {
      try {
        auto interfaces = parseIbInterfaces(*resolved);
        for (auto& interface : interfaces)
          moduleDb.add(interface);
        logInterfaces(opt, interfaces);
      }
      catch (const std::exception& e) {
        std::fprintf(stderr, "slang-mhdlc: %s\n", e.what());
        status = 1;
      }
    }
    else {
      std::fprintf(stderr, "slang-mhdlc: unsupported source file '%s'\n", resolved->c_str());
      status = 1;
    }
  }
  return status;
}

} // namespace mhdlc
