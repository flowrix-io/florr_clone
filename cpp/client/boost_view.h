#pragma once
// The boost the server last told this client (the farming boost). The
// server sends it as a Notice that starts with kBoostTag; the client
// keeps the number for the HUD instead of printing the line in chat.
#include <cstdlib>
#include <string>

namespace boost_view {
inline constexpr const char* kBoostTag = "\x01" "farm-boost:";
inline double& value() { static double v = 1.0; return v; }
inline bool& known() { static bool k = false; return k; }
/// True (and the value kept) when `text` was a boost update.
inline bool take(const std::string& text) {
    const std::string tag = kBoostTag;
    if (text.compare(0, tag.size(), tag) != 0) return false;
    value() = std::strtod(text.c_str() + tag.size(), nullptr);
    known() = true;
    return true;
}
}  // namespace boost_view
