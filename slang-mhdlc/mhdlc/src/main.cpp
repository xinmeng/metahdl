#include <cstdio>
#include <cstdlib>

#include "mhdlc/analysis_dispatch.hh"
#include "mhdlc/driver.hh"
#include "mhdlc/options.hh"

namespace {

void printEnv() {
  auto show = [](const char* name) {
    std::printf("%s: ", name);
    if (const char* value = std::getenv(name))
      std::puts(value);
    else
      std::puts("");
  };
  show("METAHDL_SEARCH_PATH");
  show("METAHDL_OUTPUT_PATH");
}

} // namespace

int main(int argc, char** argv) {
  mhdlc::Options opt;
  try {
    opt = mhdlc::parseCommandLine(argc, argv);
  } catch (const mhdlc::UsageError& e) {
    std::fprintf(stderr, "slang-mhdlc: %s\n", e.what());
    return 2;
  }

  if (opt.analysisMode)
    return mhdlc::runDesignAnalysis(opt);

  if (opt.help) {
    std::fputs(mhdlc::usageText().c_str(), stdout);
    return 0;
  }
  if (opt.version) {
    std::fputs(mhdlc::versionText().c_str(), stdout);
    return 0;
  }
  if (opt.showEnv) {
    printEnv();
    return 0;
  }

  try {
    return mhdlc::runCompiler(opt);
  } catch (const mhdlc::UsageError& e) {
    std::fprintf(stderr, "slang-mhdlc: %s\n", e.what());
    return 2;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "slang-mhdlc: %s\n", e.what());
    return 1;
  }
}
