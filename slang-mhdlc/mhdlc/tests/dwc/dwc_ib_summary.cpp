// Prints a deterministic summary of one module interface extracted by the M1
// IB parser. The DWC runner compares the text against expected/. Only counts
// and the explicitly requested sample ports are printed: the full 900+ port
// list stays out of the snapshot.
//
// Usage: dwc_ib_summary [-I <dir>]... <file> <module> [<sample-port>]...
#include <cstdio>
#include <exception>
#include <string>
#include <vector>

#include "mhdlc/ib_parser.hh"

namespace {

const char* directionName(mhdlc::PortDir dir) {
  switch (dir) {
    case mhdlc::PortDir::Input:
      return "input";
    case mhdlc::PortDir::Output:
      return "output";
    case mhdlc::PortDir::Inout:
      return "inout";
    case mhdlc::PortDir::Interface:
      return "interface";
    case mhdlc::PortDir::NonPort:
      return "nonport";
  }
  return "unknown";
}

const mhdlc::PortInfo* findPort(const mhdlc::ModuleInterface& iface,
                                const std::string& name) {
  for (const auto& port : iface.ports) {
    if (port.name == name)
      return &port;
  }
  return nullptr;
}

void usage() {
  std::fprintf(stderr, "usage: dwc_ib_summary [-I <dir>]... <file> <module> [<port>]...\n");
}

} // namespace

int main(int argc, char** argv) {
  std::vector<std::string> includePaths;
  int arg = 1;
  while (arg < argc && std::string(argv[arg]) == "-I") {
    if (arg + 1 >= argc) {
      usage();
      return 2;
    }
    includePaths.emplace_back(argv[arg + 1]);
    arg += 2;
  }
  if (argc - arg < 2) {
    usage();
    return 2;
  }
  const std::string file = argv[arg++];
  const std::string module = argv[arg++];

  try {
    const mhdlc::ModuleInterface iface =
        mhdlc::parseIbInterface(file, module, includePaths);

    size_t counts[5] = {0, 0, 0, 0, 0};
    for (const auto& port : iface.ports)
      ++counts[static_cast<size_t>(port.dir)];

    std::printf("module %s\n", iface.name.c_str());
    std::printf("ports %zu\n", iface.ports.size());
    std::printf("params %zu\n", iface.params.size());
    for (const auto& param : iface.params)
      std::printf("param %s = %s\n", param.name.c_str(), param.defaultExpr.c_str());
    std::printf("directions input=%zu output=%zu inout=%zu interface=%zu nonport=%zu\n",
                counts[static_cast<size_t>(mhdlc::PortDir::Input)],
                counts[static_cast<size_t>(mhdlc::PortDir::Output)],
                counts[static_cast<size_t>(mhdlc::PortDir::Inout)],
                counts[static_cast<size_t>(mhdlc::PortDir::Interface)],
                counts[static_cast<size_t>(mhdlc::PortDir::NonPort)]);

    for (; arg < argc; ++arg) {
      const std::string name = argv[arg];
      const mhdlc::PortInfo* port = findPort(iface, name);
      if (!port) {
        std::fprintf(stderr, "dwc_ib_summary: module '%s' has no port '%s'\n",
                     module.c_str(), name.c_str());
        return 1;
      }
      std::printf("port %s dir=%s type=%s width=%s\n", port->name.c_str(),
                  directionName(port->dir),
                  port->typeText.empty() ? "-" : port->typeText.c_str(),
                  port->widthExpr.empty() ? "1" : port->widthExpr.c_str());
    }
  }
  catch (const std::exception& e) {
    std::fprintf(stderr, "dwc_ib_summary: %s\n", e.what());
    return 1;
  }
  return 0;
}
