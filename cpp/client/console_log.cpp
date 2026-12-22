// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include "client/console_log.h"

#include <cstdarg>
#include <cstdio>
#include <deque>
#include <mutex>

namespace flix {

namespace {

// Get the console mutex.
// Time O(1), space O(1).
std::mutex& consoleMutex() {
    static std::mutex m;
    return m;
}

// Get the console store.
// Time O(1), space O(1).
std::deque<ConsoleLine>& consoleStore() {
    static std::deque<ConsoleLine> lines;
    return lines;
}

} // namespace

// Update the client log.
// Time O(lines + bytes), space O(bytes) (amortized).
void clientLog(LogLevel level, const char* format, ...) {
    char buffer[1024];
    va_list args;
    va_start(args, format);
    std::vsnprintf(buffer, sizeof buffer, format, args);
    va_end(args);
    std::fprintf(stderr, "%s\n", buffer);

    std::lock_guard<std::mutex> lock(consoleMutex());
    std::deque<ConsoleLine>& lines = consoleStore();
    lines.push_back(ConsoleLine{buffer, level, std::chrono::steady_clock::now()});
    while (lines.size() > kMaxConsoleLines)
        lines.pop_front();
}

// Get the console lines.
// Time O(1), space O(1).
std::vector<ConsoleLine> consoleLines() {
    std::lock_guard<std::mutex> lock(consoleMutex());
    const std::deque<ConsoleLine>& lines = consoleStore();
    return std::vector<ConsoleLine>(lines.begin(), lines.end());
}

} // namespace flix
