#include "mhdlc/output.hh"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <unistd.h>

namespace mhdlc {

bool screenColorsEnabled() {
  if (std::getenv("NO_COLOR") != nullptr)
    return false;
  if (const char* term = std::getenv("TERM");
      term && std::string_view(term) == "dumb")
    return false;
  return ::isatty(STDOUT_FILENO) != 0;
}

void screenWrite(std::string_view text) {
  if (!text.empty()) {
    std::fwrite(text.data(), 1, text.size(), stdout);
    if (text.back() == '\n')
      std::fflush(stdout);
  }
}

void screenPrintf(const char* format, ...) {
  va_list args;
  va_start(args, format);
  va_list sizeArgs;
  va_copy(sizeArgs, args);
  const int size = std::vsnprintf(nullptr, 0, format, sizeArgs);
  va_end(sizeArgs);
  if (size >= 0) {
    std::string text(static_cast<size_t>(size) + 1, '\0');
    std::vsnprintf(text.data(), text.size(), format, args);
    screenWrite(std::string_view(text.data(), static_cast<size_t>(size)));
  }
  va_end(args);
}

std::string screenWriteColoredText(std::string_view ansi, std::string_view text,
                                   bool colored) {
  if (!colored)
    return std::string(text);
  std::string result(ansi);
  result += text;
  result += "\x1b[0m";
  return result;
}

void screenWriteColored(std::string_view ansi, std::string_view text,
                        bool colored) {
  screenWrite(screenWriteColoredText(ansi, text, colored));
}

void flushScreen() {
  std::fflush(stdout);
}

} // namespace mhdlc
