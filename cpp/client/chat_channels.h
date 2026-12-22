#pragma once
// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <string>
namespace flix {
enum ChatTab : int {
    kTabLocal,
    kTabGlobal,
    kTabSquad,
    kTabGuild,
    kTabWhisper,
    kTabAdmin,
    kChatTabCount
};
// Check the chat tab sendable.
// Time O(1), space O(1).
constexpr bool chatTabSendable(int tab, bool fullAdmin) {
    return tab >= 0 && tab < kChatTabCount && (tab != kTabAdmin || fullAdmin);
}
// Get the chat channel command.
// Time O(bytes), space O(bytes).
inline std::string chatChannelCommand(int tab, const std::string& whisperPartner) {
    switch (tab) {
        case kTabLocal:
            return "/l ";
        case kTabSquad:
            return "/s ";
        case kTabGuild:
            return "/g ";
        case kTabWhisper:
            return "/w " + whisperPartner + " ";
        case kTabAdmin:
            return "/admin announce ";
        default:
            return {};
    }
}
}
