// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include "client/chat_bubbles.h"

#include <algorithm>

namespace flix {

// Add an entry to the chat bubbles.
// Time O(items + bytes), space O(bytes) (amortized).
void ChatBubbles::add(std::uint32_t speakerNetId, std::string text, std::uint64_t messageId) {
    if (speakerNetId == 0 || text.empty()) return;

    // Everything this speaker already had goes up a row, and anything pushed
    // past the top is gone. Only this speaker's stack moves: two flowers
    // talking at once do not shunt each other's lines around.
    for (ChatBubble& bubble : bubbles_) {
        if (bubble.speakerNetId == speakerNetId) ++bubble.row;
    }
    bubbles_.erase(std::remove_if(bubbles_.begin(), bubbles_.end(),
                                  // Choose which bubbles to remove.
                                  // Callback time O(1), space O(1).
                                  [](const ChatBubble& b) { return b.row >= kRows; }),
                   bubbles_.end());

    ChatBubble fresh;
    fresh.speakerNetId = speakerNetId;
    fresh.messageId = messageId;
    fresh.text = std::move(text);
    bubbles_.push_back(std::move(fresh));
}

// Remove an entry from the chat bubbles.
// Time O(items), space O(1).
void ChatBubbles::remove(std::uint64_t messageId) {
    if (messageId == 0) return;
    // Check the entry against the requested message ID.
    // Callback time O(1), space O(1).
    const auto found = std::find_if(bubbles_.begin(), bubbles_.end(), [messageId](const ChatBubble& b) {
        return b.messageId == messageId;
    });
    if (found == bubbles_.end()) return;
    for (ChatBubble& b : bubbles_) {
        if (b.speakerNetId == found->speakerNetId && b.row > found->row) --b.row;
    }
    bubbles_.erase(found);
}

// Update the chat bubbles.
// Time O(items), space O(1).
void ChatBubbles::update(double dtSeconds) {
    for (ChatBubble& bubble : bubbles_)
        bubble.ageSeconds += dtSeconds;
    bubbles_.erase(std::remove_if(bubbles_.begin(), bubbles_.end(),
                                  // Identify expired bubbles.
                                  // Callback time O(1), space O(1).
                                  [](const ChatBubble& b) { return b.ageSeconds >= kLifetimeSeconds; }),
                   bubbles_.end());
}

// Get the fade.
// Time O(1), space O(1).
double ChatBubbles::fade(const ChatBubble& bubble) {
    const double left = kLifetimeSeconds - bubble.ageSeconds;
    if (left >= kFadeSeconds) return 1.0;
    if (left <= 0.0) return 0.0;
    return left / kFadeSeconds;
}

} // namespace flix
