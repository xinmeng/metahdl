#pragma once

#include <string>
#include <string_view>

namespace mhdlc {

/// True when screen output is colored: only on an interactive terminal, never
/// when NO_COLOR is set or TERM is "dumb". A redirected or piped stdout is
/// not a terminal, so redirected output stays plain.
bool screenColorsEnabled();

/// Writes @a text to the screen (stdout). Text ending in a newline is flushed
/// immediately.
void screenWrite(std::string_view text);

/// Formatted variant of screenWrite.
void screenPrintf(const char* format, ...);

/// @a text wrapped in the escape sequence @a ansi and a reset when @a colored
/// is true; the plain text otherwise.
std::string screenWriteColoredText(std::string_view ansi, std::string_view text,
                                   bool colored);

/// Writes @a text tinted with @a ansi when @a colored is true.
void screenWriteColored(std::string_view ansi, std::string_view text,
                        bool colored);

/// Flushes the screen output.
void flushScreen();

} // namespace mhdlc
