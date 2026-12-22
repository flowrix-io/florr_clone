#pragma once

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// The client's log: every line the client reports about itself at run time
// -- a sprite that would not load, a map the server sent that could not be
// built, a link the browser blocked. Each line goes to stderr, as it always
// has (the browser console on the web), and is also kept here for the
// on-screen console the Show Console Logs setting draws (App::drawConsoleLogs).
//
// Not for the command line's own usage errors (client/main.cpp): those come
// before there is a window to show them in.

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace flix {

enum class LogLevel : std::uint8_t { Info, Warning, Error };

struct ConsoleLine {
    std::string text;
    LogLevel level = LogLevel::Info;
    std::chrono::steady_clock::time_point at;
};

/// How many lines the console keeps; the oldest goes first. The TypeScript
/// client's MAX_CONSOLE_LOGS.
inline constexpr std::size_t kMaxConsoleLines = 20;
/// How long a line stays on screen, the last 30% of it fading out. The
/// TypeScript client's CONSOLE_LOG_LIFETIME.
inline constexpr double kConsoleLineSeconds = 10.0;

/// Formats a line printf-style, writes it to stderr with a newline, and keeps
/// it for the on-screen console.
/// Update the client log.
/// Time O(lines + bytes), space O(bytes) (amortized).
void clientLog(LogLevel level, const char* format, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;

/// The lines kept, oldest first. A copy: a line may be logged from any
/// thread.
/// Get the console lines.
/// Time O(1), space O(1).
std::vector<ConsoleLine> consoleLines();

} // namespace flix
