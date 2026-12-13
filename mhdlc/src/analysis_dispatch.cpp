#include "mhdlc/analysis_dispatch.hh"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <unistd.h>

namespace mhdlc {

int runDesignAnalysis(const Options& opt) {
  std::string python = opt.python;
  if (python.empty()) {
    if (const char* fromEnv = std::getenv("SLANG_MHDLC_PYTHON"))
      python = fromEnv;
    else
      python = "python3";
  }

  // argv[0] must be the interpreter itself: a shebang script would otherwise
  // lose its first real argument (the kernel replaces argv[0] with the script
  // path).
  std::vector<std::string> args{python, "-m", "slang_mhdlc_py"};
  args.insert(args.end(), opt.analysisArgs.begin(), opt.analysisArgs.end());

  std::vector<char*> cargs;
  cargs.reserve(args.size() + 1);
  for (auto& arg : args)
    cargs.push_back(arg.data());
  cargs.push_back(nullptr);

  execvp(python.c_str(), cargs.data());

  std::fprintf(stderr, "slang-mhdlc: cannot exec '%s': %s\n", python.c_str(),
               std::strerror(errno));
  return 127;
}

} // namespace mhdlc
