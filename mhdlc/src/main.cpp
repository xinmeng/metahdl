#include <cstdlib>

#include "mhdlc/analysis_dispatch.hh"
#include "mhdlc/driver.hh"
#include "mhdlc/options.hh"
#include "mhdlc/output.hh"

namespace {

void printEnv() {
  auto show = [](const char* name) {
    const char* value = std::getenv(name);
    mhdlc::screenPrintf("%s: %s\n", name, value ? value : "");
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
    mhdlc::screenPrintf("mhdlc: %s\n", e.what());
    return 2;
  }

  if (opt.analysisMode)
    return mhdlc::runDesignAnalysis(opt);

  if (opt.help) {
    mhdlc::screenWrite(mhdlc::usageText());
    return 0;
  }
  if (opt.version) {
    mhdlc::screenWrite(mhdlc::versionText());
    return 0;
  }
  if (opt.showEnv) {
    printEnv();
    return 0;
  }

  try {
    return mhdlc::runCompiler(opt);
  } catch (const mhdlc::UsageError& e) {
    mhdlc::screenPrintf("mhdlc: %s\n", e.what());
    return 2;
  } catch (const std::exception& e) {
    mhdlc::screenPrintf("mhdlc: %s\n", e.what());
    return 1;
  }
}
