#include <cstdio>
#include <string>

int main(int argc, char** argv) {
  if (argc > 1 && std::string(argv[1]) == "--version") {
    std::puts("slang-mhdlc 0.1.0");
    return 0;
  }
  std::puts("slang-mhdlc: compiler mode not implemented yet");
  return 2;
}
